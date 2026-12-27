import Foundation

// A reader of the ext2 filesystem Malix keeps on its disk, as much of one as
// a boot loader is: a regular file, read by its path.  It reads what mke2fs
// makes for Malix, revision 1 at any block size, and asks for nothing more.
// The filesystem is the whole disk, or the first partition of the kind Linux
// where the disk has a partition table, as the system disk has (make system)
// and the card of a Raspberry Pi.
// No checksum is checked, no symlink is followed, and a directory that
// mke2fs indexed by hash is walked as the linear list of entries it still
// is: a block of hashes begins with an entry that has no inode, and such an
// entry is passed over.

enum Ext2Error: Error, CustomStringConvertible {
    case notExt2
    case unsupported(String)
    case notFound(String)
    case notDirectory(String)
    case notRegular(String)
    case damaged(String)

    var description: String {
        switch self {
        case .notExt2:
            return "it is not an ext2 filesystem"
        case .unsupported(let what):
            return "the filesystem is one this does not read: \(what)"
        case .notFound(let path):
            return "there is no \(path) on it"
        case .notDirectory(let path):
            return "\(path) is not a directory"
        case .notRegular(let path):
            return "\(path) is not a regular file"
        case .damaged(let what):
            return "it is damaged: \(what)"
        }
    }
}

struct Ext2Volume {
    private let fd: Int32
    private let base: UInt64          // the byte of the disk the filesystem begins at
    private let blockSize: UInt32
    private let firstDataBlock: UInt32
    private let inodesPerGroup: UInt32
    private let inodeSize: UInt32

    // Fields of the superblock, as offsets into it
    private static let magic = 0x38
    private static let revision = 0x4C
    private static let compatibleFeatures = 0x5C
    private static let incompatibleFeatures = 0x60
    private static let descriptorSize = 0xFE
    // The one incompatible feature read here is the file type in a directory
    // entry.  Any other, and a journal (which is ext3's), are refused.
    private static let filetype: UInt32 = 0x2
    private static let journal: UInt32 = 0x4

    init(imageURL: URL) throws {
        let opened = open(imageURL.path, O_RDONLY)
        guard opened >= 0 else {
            throw Ext2Error.notExt2
        }
        var keep = false
        defer {
            if !keep {
                close(opened)
            }
        }

        // Where the filesystem begins: at the first byte of the disk, or at the
        // first partition of the kind Linux where the first sector is a
        // partition table.  The entry is the kind at 4 of its 16 bytes, and the
        // first sector at 8.
        var base: UInt64 = 0
        let sector = try Ext2Volume.read(opened, 0, 512)
        if Ext2Volume.u16(sector, 510) == 0xAA55 {
            for entry in 0..<4 {
                let at = 446 + 16 * entry
                if sector[at + 4] == 0x83 {
                    base = UInt64(Ext2Volume.u32(sector, at + 8)) * 512
                    break
                }
            }
            guard base != 0 else {
                throw Ext2Error.unsupported("a partition table with no partition of the kind Linux")
            }
        }

        // The superblock is 1024 bytes into the filesystem, whatever the block size
        let superblock = try Ext2Volume.read(opened, Int64(base) + 1024, 1024)
        guard Ext2Volume.u16(superblock, Ext2Volume.magic) == 0xEF53 else {
            throw Ext2Error.notExt2
        }
        guard Ext2Volume.u32(superblock, Ext2Volume.revision) == 1 else {
            throw Ext2Error.unsupported("revision 0, which keeps no file types in its entries")
        }
        let incompatible = Ext2Volume.u32(superblock, Ext2Volume.incompatibleFeatures)
        guard incompatible & ~Ext2Volume.filetype == 0,
              Ext2Volume.u32(superblock, Ext2Volume.compatibleFeatures) & Ext2Volume.journal == 0,
              Ext2Volume.u16(superblock, Ext2Volume.descriptorSize) <= 32 else {
            throw Ext2Error.unsupported("it has a journal, or a feature that is ext4's")
        }

        let size = UInt32(1024) << Ext2Volume.u32(superblock, 0x18)
        let group = Ext2Volume.u32(superblock, 0x28)
        let inode = UInt32(Ext2Volume.u16(superblock, 0x58))
        guard size == 1024 || size == 2048 || size == 4096, group > 0, inode >= 128 else {
            throw Ext2Error.damaged("the superblock says what cannot be")
        }
        fd = opened
        self.base = base
        blockSize = size
        firstDataBlock = Ext2Volume.u32(superblock, 0x14)
        inodesPerGroup = group
        inodeSize = inode
        keep = true
    }

    // The regular file at PATH, its bytes.  Absolute, as on the disk.
    func readFile(_ path: String) throws -> Data {
        var number: UInt32 = 2       // the root directory's inode
        var soFar = ""
        for component in path.split(separator: "/").map(String.init) {
            soFar += "/" + component
            let directory = try inode(number)
            guard Ext2Volume.u16(directory, 0) & 0xF000 == 0x4000 else {
                throw Ext2Error.notDirectory(soFar)
            }
            do {
                number = try lookup(try contents(directory), component)
            } catch let error as Ext2Error {
                if case .notFound = error {
                    throw Ext2Error.notFound(soFar)
                }
                throw error
            }
        }
        let file = try inode(number)
        guard Ext2Volume.u16(file, 0) & 0xF000 == 0x8000 else {
            throw Ext2Error.notRegular(path)
        }
        return Data(try contents(file))
    }

    // ---- below: the format

    private static func u16(_ bytes: [UInt8], _ offset: Int) -> UInt16 {
        UInt16(bytes[offset]) | UInt16(bytes[offset + 1]) << 8
    }

    private static func u32(_ bytes: [UInt8], _ offset: Int) -> UInt32 {
        UInt32(bytes[offset]) | UInt32(bytes[offset + 1]) << 8
            | UInt32(bytes[offset + 2]) << 16 | UInt32(bytes[offset + 3]) << 24
    }

    private static func read(_ fd: Int32, _ offset: Int64, _ length: Int) throws -> [UInt8] {
        var bytes = [UInt8](repeating: 0, count: length)
        let done = bytes.withUnsafeMutableBytes { raw in
            pread(fd, raw.baseAddress, length, offset)
        }
        guard done == length else {
            throw Ext2Error.damaged("a read of \(length) bytes at \(offset) did not come whole")
        }
        return bytes
    }

    private func read(_ offset: UInt64, _ length: Int) throws -> [UInt8] {
        try Ext2Volume.read(fd, Int64(base + offset), length)
    }

    private func block(_ number: UInt32) throws -> [UInt8] {
        try read(UInt64(number) * UInt64(blockSize), Int(blockSize))
    }

    // Inode NUMBER, in the table of its block group.  The group descriptors
    // sit in the block after the superblock's, 32 bytes each.
    private func inode(_ number: UInt32) throws -> [UInt8] {
        guard number > 0 else {
            throw Ext2Error.damaged("inode 0 is named")
        }
        let group = (number - 1) / inodesPerGroup
        let index = (number - 1) % inodesPerGroup
        let descriptor = try read(UInt64(firstDataBlock + 1) * UInt64(blockSize)
                                    + UInt64(group) * 32, 32)
        let table = Ext2Volume.u32(descriptor, 0x08)
        return try read(UInt64(table) * UInt64(blockSize) + UInt64(index) * UInt64(inodeSize),
                        Int(inodeSize))
    }

    // The entry for NAME in a directory's bytes: its inode's number.  An
    // entry is the inode's number, the length of the entry, the length of
    // the name, the type of the file, and the name.
    private func lookup(_ directory: [UInt8], _ name: String) throws -> UInt32 {
        let wanted = Array(name.utf8)
        var offset = 0
        while offset + 8 <= directory.count {
            let inode = Ext2Volume.u32(directory, offset)
            let record = Int(Ext2Volume.u16(directory, offset + 4))
            let length = Int(directory[offset + 6])
            guard record >= 8, offset + record <= directory.count else {
                throw Ext2Error.damaged("a directory entry runs past its block")
            }
            if inode != 0, length == wanted.count,
               Array(directory[(offset + 8)..<(offset + 8 + length)]) == wanted {
                return inode
            }
            offset += record
        }
        throw Ext2Error.notFound(name)
    }

    // What an inode's file holds, to the byte its size says
    private func contents(_ inode: [UInt8]) throws -> [UInt8] {
        let size = Ext2Volume.u32(inode, 0x04)
        guard Ext2Volume.u32(inode, 0x6C) == 0 else {
            throw Ext2Error.unsupported("a file larger than four gigabytes")
        }
        var bytes = [UInt8]()
        bytes.reserveCapacity(Int(size))
        var wanted = Int(size)
        var logical: UInt32 = 0
        while wanted > 0 {
            let number = try dataBlock(logical, of: inode)
            let take = min(Int(blockSize), wanted)
            if number == 0 {
                bytes.append(contentsOf: [UInt8](repeating: 0, count: take))     // a hole
            } else {
                bytes.append(contentsOf: try block(number)[0..<take])
            }
            wanted -= take
            logical += 1
        }
        return bytes
    }

    // The block on the disk that holds logical block NUMBER of a file: one
    // of twelve named in the inode, or under the indirect, the double and
    // the triple indirect block after them.  Zero for a hole.
    private func dataBlock(_ number: UInt32, of inode: [UInt8]) throws -> UInt32 {
        let named = (0..<15).map { Ext2Volume.u32(inode, 0x28 + 4 * $0) }
        if number < 12 {
            return named[Int(number)]
        }
        let pointers = blockSize / 4
        var rest = number - 12
        var span: UInt32 = 1
        for depth in 1...3 {
            span *= pointers
            if rest < span {
                return try indirect(named[11 + depth], rest, depth: depth, pointers: pointers)
            }
            rest -= span
        }
        throw Ext2Error.damaged("a file names a block past its triple indirect ones")
    }

    private func indirect(_ table: UInt32, _ index: UInt32, depth: Int, pointers: UInt32) throws -> UInt32 {
        let entry = Ext2Volume.u32(try block(table), 4 * Int(index / span(depth: depth, pointers: pointers)))
        if depth == 1 {
            return entry
        }
        return try indirect(entry, index % span(depth: depth, pointers: pointers),
                            depth: depth - 1, pointers: pointers)
    }

    // How many data blocks one entry of a table at DEPTH stands for
    private func span(depth: Int, pointers: UInt32) -> UInt32 {
        var span: UInt32 = 1
        for _ in 1..<depth {
            span *= pointers
        }
        return span
    }
}
