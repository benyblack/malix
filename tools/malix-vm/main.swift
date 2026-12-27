import AppKit
import CryptoKit
import Darwin
import Dispatch
import Foundation
import Virtualization

// MARK: - Guest Screen

// The scanout geometry: one 1024x768 virtio-gpu framebuffer, shared by the
// device configuration, the AppKit window and --inject's pixel coordinates.
private let guestScreenWidth = 1024
private let guestScreenHeight = 768

// MARK: - Helpers

private func writeStderr(_ message: String) {
    if let data = message.data(using: .utf8) {
        FileHandle.standardError.write(data)
    }
}

private func fail(_ message: String, exitCode: Int32 = 1) -> Never {
    takeKernelFilesAway()
    TerminalController.restore()
    writeStderr("malix-vm: error: \(message)\n")
    exit(exitCode)
}

private func printUsage(to handle: FileHandle = .standardOutput) {
    let usage = """
    Usage: malix-vm --kernel <path> [options]
           malix-vm --disk <path> [options]      a kernel installed on the disk

    Native Apple Silicon macOS VM launcher using Virtualization.framework.

    Options:
      --kernel <path>     Path to ARM64 Linux-format kernel Image: the one
                          booted at launch, and the one a reboot falls back
                          on when the disk holds none
      --initrd <path>     Path to initial ramdisk image
      --disk <path>       Path to raw disk image (virtio-blk, read-write)
      --cmdline <str>     Kernel command line (default: "console=hvc0")
      --cpus <n>          Number of vCPUs (default: 4, clamped to host limits)
      --mem <MiB>         Guest memory size in MiB (default: 128)
      --net               Attach a NAT virtio-net device
      --gpu               Attach a virtio-gpu device with a 1024x768 scanout
                          (works in headless mode for automated tests), plus
                          the USB keyboard + pointing input devices
      --gui               Open a native macOS window showing the Malix
                          virtio-gpu framebuffer (implies --gpu; the window
                          sends keyboard and pointer events to the VM; unless
                          --cmdline is given, the kernel command line gains
                          " desktop" so init starts the desktop)
      --inject <file>     Replay <file> as timed input into the VM (implies
                          --gpu; the window stays off screen unless --gui is
                          given, and the VM keeps running when the script
                          ends).  One action per line, # starts a comment:
                            wait <seconds>      pause before the next action
                            key <characters>    type text; \\n Return, \\b
                                                Backspace, \\e Escape, \\t Tab
                            move <x> <y>        pointer position, pixels from
                                                the top-left of the screen
                            down | up | click   the mouse button: the left one,
                                                or the right one when the line
                                                ends in "right"
      --inject-dry-run <file>
                          Parse an --inject script, print one line per action
                          with its absolute time in seconds, and exit without
                          booting a VM
      -h, --help          Show this help message and exit

    The kernel on the disk:
      The first --disk may hold the machine's kernel, as `make install` puts
      it there on Malix: /malix.img, with /malix.img.sha256 beside it.  The
      image is booted only when the two agree.  Without --kernel the machine
      boots it from launch on, and a reboot, a `reboot` in the guest, always
      reads the disk again: make -C /src install, then reboot, and the
      machine comes back in the kernel it built.
    """
    if let data = (usage + "\n").data(using: .utf8) {
        handle.write(data)
    }
}

// MARK: - CLI Options

private struct Options {
    var kernelPath: String?
    var initrdPath: String?
    var diskPaths: [String] = []
    var cmdline: String = "console=hvc0"
    var cmdlineUserSpecified = false
    var cpus: Int = 4
    var memoryMiB: UInt64 = 128
    var enableNet: Bool = false
    var enableGpu: Bool = false
    var enableGui: Bool = false
    var injectScriptPath: String?
    var injectDryRunPath: String?
}

private func parseArguments(_ args: [String]) -> Options {
    var options = Options()
    var index = 1

    func requireValue(for flag: String) -> String {
        guard index + 1 < args.count else {
            fail("missing value for \(flag) (use --help for usage)", exitCode: 2)
        }
        index += 1
        return args[index]
    }

    while index < args.count {
        let arg = args[index]
        switch arg {
        case "--help", "-h":
            printUsage(to: .standardOutput)
            exit(0)
        case "--kernel":
            options.kernelPath = requireValue(for: arg)
        case "--initrd":
            options.initrdPath = requireValue(for: arg)
        case "--disk":
            options.diskPaths.append(requireValue(for: arg))
        case "--cmdline":
            options.cmdline = requireValue(for: arg)
            options.cmdlineUserSpecified = true
        case "--cpus":
            let raw = requireValue(for: arg)
            guard let count = Int(raw), count > 0 else {
                fail("invalid value for --cpus: '\(raw)' (expected positive integer)", exitCode: 2)
            }
            options.cpus = count
        case "--mem":
            let raw = requireValue(for: arg)
            guard let mib = UInt64(raw), mib > 0 else {
                fail("invalid value for --mem: '\(raw)' (expected positive integer MiB)", exitCode: 2)
            }
            options.memoryMiB = mib
        case "--net":
            options.enableNet = true
        case "--gpu":
            options.enableGpu = true
        case "--gui":
            options.enableGui = true
            options.enableGpu = true
        case "--inject":
            options.injectScriptPath = requireValue(for: arg)
            options.enableGpu = true   // replay needs the USB input devices
        case "--inject-dry-run":
            options.injectDryRunPath = requireValue(for: arg)
        default:
            fail("unknown option: '\(arg)' (use --help for usage)", exitCode: 2)
        }
        index += 1
    }

    if options.injectScriptPath != nil, options.injectDryRunPath != nil {
        fail("--inject and --inject-dry-run cannot be combined", exitCode: 2)
    }

    // --gui asks the guest for the desktop: init reads /proc/cmdline and
    // starts it when it finds the token.  A user-supplied command line is
    // left alone.  Flag order does not matter, hence the post-parse append.
    if options.enableGui && !options.cmdlineUserSpecified {
        options.cmdline += " desktop"
    }
    // reboot=host lets the kernel ask this window to start the machine
    // again, instead of the firmware, which would restart it from the file
    // it was given at launch (kernel/arch/aarch64/psci.c says the words).
    // Left out of a command line the user wrote themselves.
    if !options.cmdlineUserSpecified {
        options.cmdline += " reboot=host"
    }

    return options
}

private func validateFileURL(path: String, label: String) -> URL {
    let url = URL(fileURLWithPath: path)
    var isDir: ObjCBool = false
    guard FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir) else {
        fail("\(label) not found: \(path)")
    }
    guard !isDir.boolValue else {
        fail("\(label) is a directory, expected a file: \(path)")
    }
    return url
}

// MARK: - The Kernel

// What the machine boots: the bytes of an ARM64 Linux Image, and where they
// came from.  Its sha256 is said of every boot, so that what the machine
// runs is on record.
private struct KernelImage {
    enum Source {
        case file(URL)                     // a --kernel file, handed to the boot loader as it is
        case disk(String)                  // /malix.img on the disk at that path, which carries no system
        case system(String, path: String)  // a kernel at that path on a disk which is the root of a system
    }

    let data: Data
    let source: Source

    var origin: String {
        switch source {
        case .file(let url): return url.path
        case .disk(let disk): return "/malix.img from the disk \(disk)"
        case .system(let disk, let path): return "\(path) from the disk \(disk)"
        }
    }

    // A system disk is the root of what it boots: the kernel is told to take it as /
    var rootIsTheDisk: Bool {
        if case .system = source {
            return true
        }
        return false
    }

    var sha256: String {
        SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }
}

private enum KernelError: Error, CustomStringConvertible {
    case notAnImage(String)
    case noKernelOnDisk(String)
    case nothingToBoot

    var description: String {
        switch self {
        case .notAnImage(let why):
            return why
        case .noKernelOnDisk(let why):
            return "the disk holds no kernel to boot: \(why).  A kernel is put there by make install "
                 + "on Malix, or by make vm-disk here"
        case .nothingToBoot:
            return "nothing to boot: --kernel <path>, or --disk with a kernel installed on it "
                 + "(use --help for usage)"
        }
    }
}

// The header of an ARM64 Linux Image, as Documentation/arch/arm64/booting.rst
// has it: an instruction that branches past the header, the loader's fields,
// and the magic at 56.  It is read before the boot loader is given a file,
// since all the boot loader says of a bad one is that the machine failed to
// start.
private func kernelImage(from data: Data, source: KernelImage.Source) throws -> KernelImage {
    func u32(_ offset: Int) -> UInt32 {
        data.subdata(in: offset..<offset + 4).withUnsafeBytes { $0.loadUnaligned(as: UInt32.self) }
    }
    func u64(_ offset: Int) -> UInt64 {
        data.subdata(in: offset..<offset + 8).withUnsafeBytes { $0.loadUnaligned(as: UInt64.self) }
    }
    let image = KernelImage(data: data, source: source)
    guard data.count >= 64 else {
        throw KernelError.notAnImage("\(image.origin) is too short to be a kernel image")
    }
    guard data.subdata(in: 56..<60) == Data("ARM\u{64}".utf8) else {
        throw KernelError.notAnImage("\(image.origin) is not an ARM64 Linux Image: no magic at 56")
    }
    guard u32(0) >> 26 == 0x05, u32(4) == 0 else {
        throw KernelError.notAnImage("\(image.origin) is not an ARM64 Linux Image: "
                                   + "its first word is not a branch past the header")
    }
    guard u64(16) >= UInt64(data.count) else {
        throw KernelError.notAnImage("\(image.origin) says its image is \(u64(16)) bytes, "
                                   + "and the file holds \(data.count)")
    }
    return image
}

private func kernelImage(fileAt url: URL) throws -> KernelImage {
    try kernelImage(from: Data(contentsOf: url), source: .file(url))
}

// The kernel on the first disk, where make install puts it on Malix.  Three
// names are looked at, in this order: /boot/malix.img, the kernel of a disk
// which is the system itself, and its own root when it boots; /boot/malix.old.img,
// the one before it, which make install keeps for where the new one is not
// whole; and /malix.img, the kernel of a disk which carries a kernel and
// nothing else, for a machine whose root is the tree in the image.  Each with
// its sha256 beside it: both, and in agreement, or it is passed over, and the
// reasons are said where another is taken in its place.  An install cut short
// leaves an image under the sum of the one before it, or under no sum at all,
// and a kernel that is not whole is never booted.
private func kernelOnDisk(_ diskPath: String) throws -> KernelImage {
    let volume: Ext2Volume
    do {
        volume = try Ext2Volume(imageURL: URL(fileURLWithPath: diskPath))
    } catch {
        throw KernelError.noKernelOnDisk("\(diskPath): \(error)")
    }
    let lookedAt: [(path: String, source: KernelImage.Source)] = [
        ("/boot/malix.img", .system(diskPath, path: "/boot/malix.img")),
        ("/boot/malix.old.img", .system(diskPath, path: "/boot/malix.old.img")),
        ("/malix.img", .disk(diskPath)),
    ]
    var passedOver: [String] = []
    for candidate in lookedAt {
        let sumPath = candidate.path + ".sha256"
        let sumFile: Data
        do {
            sumFile = try volume.readFile(sumPath)
        } catch Ext2Error.notFound(_) {
            do {
                _ = try volume.readFile(candidate.path)
                passedOver.append("\(candidate.path) on it has no sha256, as after an install cut short")
            } catch Ext2Error.notFound(_) {
                // nothing is installed under that name
            } catch let error as Ext2Error {
                passedOver.append("\(candidate.path) on it: \(error)")
            }
            continue
        } catch let error as Ext2Error {
            passedOver.append("\(error)")
            continue
        }
        let firstWord = String(decoding: sumFile.prefix(128), as: UTF8.self)
            .split(whereSeparator: { $0 == " " || $0 == "\n" || $0 == "\r" }).first
        guard let sum = firstWord?.lowercased(), sum.count == 64,
              sum.allSatisfy({ $0.isHexDigit }) else {
            passedOver.append("\(sumPath) on it holds no sha256")
            continue
        }
        do {
            let image = try kernelImage(from: volume.readFile(candidate.path), source: candidate.source)
            guard image.sha256 == sum else {
                passedOver.append("\(candidate.path) on it does not agree with \(sumPath), "
                                  + "as after an install cut short")
                continue
            }
            if !passedOver.isEmpty {
                writeStderr("malix-vm: \(candidate.path) is taken: \(passedOver.joined(separator: "; "))\n")
            }
            return image
        } catch let error as Ext2Error {
            passedOver.append("\(error)")
        } catch let error as KernelError {
            passedOver.append("\(error)")
        }
    }
    throw KernelError.noKernelOnDisk(passedOver.isEmpty
        ? "\(diskPath): there is no /malix.img.sha256 on it"
        : "\(diskPath): " + passedOver.joined(separator: "; "))
}

// The kernel a boot takes.  At launch an explicit --kernel is booted and the
// disk is not looked at.  A restart reads the disk first, for that is what a
// reboot is for, the kernel make install has just put there, and falls back
// on --kernel when the disk holds none, saying why.
private func kernelToBoot(options: Options, atRestart: Bool) throws -> KernelImage {
    if !atRestart, let kernelPath = options.kernelPath {
        return try kernelImage(fileAt: validateFileURL(path: kernelPath, label: "kernel image"))
    }
    guard let disk = options.diskPaths.first else {
        throw KernelError.nothingToBoot
    }
    do {
        return try kernelOnDisk(disk)
    } catch let error as KernelError {
        guard let kernelPath = options.kernelPath else {
            throw error
        }
        if atRestart {
            writeStderr("malix-vm: \(error.description)\n")
        }
        return try kernelImage(fileAt: validateFileURL(path: kernelPath, label: "kernel image"))
    }
}

// MARK: - Input Injection

// One parsed line of an --inject script.  `time` is absolute: seconds from
// the start of the replay, accumulated over the preceding `wait` actions.
private struct InjectAction {
    enum Kind {
        case wait(seconds: Double)
        case key(text: String)             // escapes already decoded
        case move(x: Double, y: Double)    // guest screen pixels, top-left origin
        case mouseDown(button: Int)       // 1 left, 2 right
        case mouseUp(button: Int)
        case click(button: Int)
    }

    let time: Double
    let kind: Kind

    // One stable line for --inject-dry-run: the absolute time plus the action
    // as it will be performed (escapes re-encoded so the output stays one
    // line).  A wait prints the clock after its pause, which is when the
    // actions behind it fire.
    var dryRunLine: String {
        let clock = String(format: "%.3f", time)
        switch kind {
        case .wait(let seconds):
            return "\(clock) wait \(String(format: "%.3f", seconds))"
        case .key(let text):
            return "\(clock) key \(escapeKeyText(text))"
        case .move(let x, let y):
            return "\(clock) move \(injectNumberText(x)) \(injectNumberText(y))"
        case .mouseDown(let button):
            return "\(clock) down\(injectButtonText(button))"
        case .mouseUp(let button):
            return "\(clock) up\(injectButtonText(button))"
        case .click(let button):
            return "\(clock) click\(injectButtonText(button))"
        }
    }
}

// The button as a script line spells it: nothing for the left one
private func injectButtonText(_ button: Int) -> String {
    button == 2 ? " right" : ""
}

private func injectNumberText(_ value: Double) -> String {
    value == value.rounded() ? String(Int(value)) : String(format: "%g", value)
}

private func injectError(_ path: String, _ lineNo: Int, _ why: String) -> Never {
    fail("\(path):\(lineNo): \(why)", exitCode: 2)
}

// The `key` action takes literal text with the escapes \n (Return), \b
// (Backspace), \e (Escape), \t (Tab) and \\ (a literal backslash).
private func decodeKeyEscapes(_ text: String, path: String, lineNo: Int) -> String {
    var decoded = ""
    let chars = Array(text)
    var i = 0
    while i < chars.count {
        if chars[i] != "\\" {
            decoded.append(chars[i])
            i += 1
            continue
        }
        guard i + 1 < chars.count else {
            injectError(path, lineNo, "trailing '\\' (supported escapes: \\n \\b \\e \\t \\\\)")
        }
        switch chars[i + 1] {
        case "n": decoded.append("\n")
        case "b": decoded.append("\u{7F}")   // Backspace, as a real key event reports it
        case "e": decoded.append("\u{1B}")
        case "t": decoded.append("\t")
        case "\\": decoded.append("\\")
        default:
            injectError(path, lineNo, "unknown escape '\\\(chars[i + 1])' (supported: \\n \\b \\e \\t \\\\)")
        }
        i += 2
    }
    return decoded
}

private func escapeKeyText(_ text: String) -> String {
    var encoded = ""
    for ch in text {
        switch ch {
        case "\n": encoded += "\\n"
        case "\u{7F}": encoded += "\\b"
        case "\u{1B}": encoded += "\\e"
        case "\t": encoded += "\\t"
        case "\\": encoded += "\\\\"
        default: encoded.append(ch)
        }
    }
    return encoded
}

// macOS virtual key codes (kVK_ANSI) for a US keyboard, so that each typed
// character becomes the right USB HID usage code on the VM's keyboard instead
// of "whatever key code 0 is".
private let unshiftedVirtualKeyCodes: [Character: UInt16] = [
    "a": 0x00, "s": 0x01, "d": 0x02, "f": 0x03, "h": 0x04, "g": 0x05,
    "z": 0x06, "x": 0x07, "c": 0x08, "v": 0x09, "b": 0x0B, "q": 0x0C,
    "w": 0x0D, "e": 0x0E, "r": 0x0F, "y": 0x10, "t": 0x11, "1": 0x12,
    "2": 0x13, "3": 0x14, "4": 0x15, "6": 0x16, "5": 0x17, "=": 0x18,
    "9": 0x19, "7": 0x1A, "-": 0x1B, "8": 0x1C, "0": 0x1D, "]": 0x1E,
    "o": 0x1F, "u": 0x20, "[": 0x21, "i": 0x22, "p": 0x23, "\n": 0x24,
    "l": 0x25, "j": 0x26, "'": 0x27, "k": 0x28, ";": 0x29, "\\": 0x2A,
    ",": 0x2B, "/": 0x2C, "n": 0x2D, "m": 0x2E, ".": 0x2F, "\t": 0x30,
    " ": 0x31, "`": 0x32, "\u{7F}": 0x33, "\u{1B}": 0x35,
]

private let shiftedVirtualKeyCodes: [Character: UInt16] = [
    "!": 0x12, "@": 0x13, "#": 0x14, "$": 0x15, "%": 0x17, "^": 0x16,
    "&": 0x1A, "*": 0x1C, "(": 0x19, ")": 0x1D, "_": 0x1B, "+": 0x18,
    "{": 0x21, "}": 0x1E, "|": 0x2A, ":": 0x29, "\"": 0x27, "<": 0x2B,
    ">": 0x2F, "?": 0x2C, "~": 0x32,
]

// Which physical key (and shift state) types `character`, or nil when there
// is no key for it on the mapped keyboard.
private func keyPlan(for character: Character) -> (keyCode: UInt16, needsShift: Bool)? {
    if let code = unshiftedVirtualKeyCodes[character] {
        return (code, false)
    }
    if let code = shiftedVirtualKeyCodes[character] {
        return (code, true)
    }
    if character.isASCII, character.isLetter,
       let lower = character.lowercased().first,
       let code = unshiftedVirtualKeyCodes[lower] {
        return (code, true)
    }
    return nil
}

private func parseInjectScript(at path: String) -> [InjectAction] {
    guard let data = FileManager.default.contents(atPath: path) else {
        fail("inject script not found: \(path)")
    }
    let text = String(decoding: data, as: UTF8.self)

    var actions: [InjectAction] = []
    var time: Double = 0

    for (offset, rawLine) in text.split(separator: "\n", omittingEmptySubsequences: false).enumerated() {
        let lineNo = offset + 1
        var line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)

        // "#" starts a comment: strip it and everything after it.
        if let hash = line.firstIndex(of: "#") {
            line = String(line[line.startIndex..<hash]).trimmingCharacters(in: .whitespaces)
        }
        if line.isEmpty { continue }

        // Everything after the first space is the command's argument; for
        // `key` that argument is typed verbatim, spaces included.
        let parts = line.split(separator: " ", maxSplits: 1)
        let command = String(parts[0])
        let argument = parts.count > 1 ? String(parts[1]) : ""

        switch command {
        case "wait":
            guard let seconds = Double(argument), seconds.isFinite, seconds >= 0 else {
                injectError(path, lineNo, "invalid wait duration '\(argument)' (expected non-negative seconds)")
            }
            time += seconds
            actions.append(InjectAction(time: time, kind: .wait(seconds: seconds)))
        case "key":
            guard !argument.isEmpty else {
                injectError(path, lineNo, "key needs characters (e.g. 'key ls -l\\n')")
            }
            let decoded = decodeKeyEscapes(argument, path: path, lineNo: lineNo)
            for ch in decoded where keyPlan(for: ch) == nil {
                injectError(path, lineNo, "cannot type '\(ch)' (no key for it on the mapped US keyboard)")
            }
            actions.append(InjectAction(time: time, kind: .key(text: decoded)))
        case "move":
            let coords = argument.split(separator: " ").map(String.init)
            guard coords.count == 2,
                  let x = Double(coords[0]), let y = Double(coords[1]),
                  x.isFinite, y.isFinite,
                  x >= 0, y >= 0,
                  x < Double(guestScreenWidth), y < Double(guestScreenHeight)
            else {
                injectError(path, lineNo, "invalid move '\(argument)' (expected 'move <x> <y>' within 0..<\(guestScreenWidth), 0..<\(guestScreenHeight))")
            }
            actions.append(InjectAction(time: time, kind: .move(x: x, y: y)))
        case "down", "up", "click":
            // the left button unless the line names the right one
            let button: Int
            switch argument {
            case "", "left":
                button = 1
            case "right":
                button = 2
            default:
                injectError(path, lineNo, "unknown button '\(argument)' (expected left or right)")
            }
            switch command {
            case "down":
                actions.append(InjectAction(time: time, kind: .mouseDown(button: button)))
            case "up":
                actions.append(InjectAction(time: time, kind: .mouseUp(button: button)))
            default:
                actions.append(InjectAction(time: time, kind: .click(button: button)))
            }
        default:
            injectError(path, lineNo, "unknown action '\(command)' (expected wait, key, move, down, up or click)")
        }
    }

    return actions
}

// --inject-dry-run: parse the script and echo the schedule without booting a
// VM, so the parser and its timing arithmetic can be pinned by unit tests.
private func dryRunInjectScript(at path: String) {
    for action in parseInjectScript(at: path) {
        print(action.dryRunLine)
    }
}

// MARK: - Terminal Raw Mode

private enum TerminalController {
    private nonisolated(unsafe) static var originalTermios = termios()
    private nonisolated(unsafe) static var isRawMode = false

    static func enableRawMode() {
        guard isatty(STDIN_FILENO) != 0 else { return }
        var current = termios()
        guard tcgetattr(STDIN_FILENO, &current) == 0 else { return }

        originalTermios = current
        var raw = current
        cfmakeraw(&raw)

        if tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0 {
            isRawMode = true
            atexit {
                TerminalController.restore()
            }
        }
    }

    static func restore() {
        guard isRawMode else { return }
        var saved = originalTermios
        _ = tcsetattr(STDIN_FILENO, TCSANOW, &saved)
        isRawMode = false
    }
}

// MARK: - The Console

// The guest's serial line passes through here on its way to the terminal: a
// thread reads what the guest writes, passes it on, and looks out for the
// words the kernel says when it asks for the machine to be started again
// (kernel/arch/aarch64/psci.c).  On them the machine is stopped here and
// another is started, from the disk.
private final class ConsoleRelay {
    private static let restartRequest = Data("[reboot] malix-vm: start the machine again".utf8)

    // what the guest's serial port writes to
    let guestEnd: FileHandle
    private let readFD: Int32
    private let lock = NSLock()
    private var undetermined = Data()     // the tail a request may still begin in
    private var requestSeen = false
    private var quitting = false
    private var relayGone = false          // the relay has left: the guest's end is closed
    private var exitCode: Int32 = 0
    var onRequestRestart: (() -> Void)?   // called on the main thread

    init() {
        var fds: [Int32] = [0, 0]
        guard pipe(&fds) == 0 else {
            fail("could not make a pipe for the console")
        }
        readFD = fds[0]
        guestEnd = FileHandle(fileDescriptor: fds[1], closeOnDealloc: true)
    }

    deinit {
        close(readFD)
    }

    func start() {
        Thread.detachNewThread { [self] in relay() }
    }

    // The request was answered: the kernel of the next boot may say it again
    func requestAnswered() {
        lock.lock()
        requestSeen = false
        lock.unlock()
    }

    // What the guest still has to say is passed on, and the process leaves
    // with CODE, the terminal put back first.  The relay does that, on its
    // own thread, at its next look; has it left already, the caller does.
    // Should nothing come of it in five seconds, the process is left as it
    // stands.
    func quit(code: Int32) -> Never {
        lock.lock()
        quitting = true
        exitCode = code
        let gone = relayGone
        lock.unlock()
        if gone {
            lock.lock()
            leave()
        }
        Thread.sleep(forTimeInterval: 5)
        TerminalController.restore()
        exit(code)
    }

    // The relay.  The guest is waited for without the lock, which is held
    // for the reading of what came and for a look at the flags, and for
    // nothing longer: the main thread comes to the lock to say the process
    // is leaving, and must not stand behind a thread that holds it while it
    // waits for the guest, which can be for good.
    private func relay() {
        while true {
            let arrived = guestSaysSomething(within: 20)
            lock.lock()
            if quitting {
                leave()
            }
            if arrived && takeWhatArrived() == .closed {
                relayGone = true
                lock.unlock()
                return
            }
            lock.unlock()
        }
    }

    // The rest of what the guest said is passed on, and the process leaves.
    // Only with the lock held.
    private func leave() -> Never {
        // The machine has stopped: what it said last may still be on its
        // way, so the pipe is read until it stays quiet a moment.
        var quiet = 0
        for _ in 0..<100 {
            if !guestSaysSomething(within: 20) {
                quiet += 1
                if quiet == 3 {
                    break
                }
            } else if takeWhatArrived() == .closed {
                break
            }
        }
        takeKernelFilesAway()
        TerminalController.restore()
        exit(exitCode)
    }

    private enum Arrival {
        case passed      // something came, and is on the terminal
        case closed      // the guest's end of the pipe is gone
    }

    // Whether the guest wrote something in TIMEOUT milliseconds.  Held by
    // no lock: the relay alone waits.
    private func guestSaysSomething(within timeout: Int32) -> Bool {
        var pending = pollfd(fd: readFD, events: Int16(POLLIN), revents: 0)
        return poll(&pending, 1, timeout) > 0
    }

    // What the guest wrote: read, passed on to the terminal, and looked
    // into for the kernel's request.  Only with the lock held, after
    // guestSaysSomething said there is something.
    private func takeWhatArrived() -> Arrival {
        var buffer = [UInt8](repeating: 0, count: 16384)
        let count = read(readFD, &buffer, buffer.count)
        guard count > 0 else {
            return count == 0 || errno != EINTR ? .closed : .passed
        }
        let said = Data(buffer[0..<count])
        said.withUnsafeBytes { raw in
            var offset = 0
            while offset < raw.count {
                let written = write(STDOUT_FILENO, raw.baseAddress! + offset, raw.count - offset)
                if written > 0 {
                    offset += written
                } else if written < 0 && errno == EINTR {
                    continue
                } else {
                    return
                }
            }
        }
        if !requestSeen {
            undetermined.append(said)
            if undetermined.range(of: ConsoleRelay.restartRequest) != nil {
                requestSeen = true
                DispatchQueue.main.async { [weak self] in self?.onRequestRestart?() }
            }
            undetermined = undetermined.count > ConsoleRelay.restartRequest.count - 1
                ? Data(undetermined.suffix(ConsoleRelay.restartRequest.count - 1)) : undetermined
        }
        return .passed
    }
}

// MARK: - The Machine
// One machine at a time, each started with the kernel of its own boot: at
// launch the one --kernel names, and on a restart the one on the disk.
private final class MachineController {
    let options: Options
    let console = ConsoleRelay()
    private(set) var machine: VZVirtualMachine?
    private var delegate: VMDelegate?
    private var view: VZVirtualMachineView?
    private var boots = 0
    private var restarting = false

    init(options: Options) {
        self.options = options
    }

    // The machine is shown in VIEW, and a restart puts the next one in it
    func show(in view: VZVirtualMachineView) {
        self.view = view
    }

    func run(injectActions: [InjectAction]) -> Never {
        console.onRequestRestart = { [weak self] in self?.restartRequested() }
        console.start()
        let signalSources = installSignalHandlers(for: self)
        TerminalController.enableRawMode()
        if options.enableGui || options.injectScriptPath != nil {
            runAppWindow(controller: self, injectActions: injectActions)
        }
        boot()
        withExtendedLifetime((self, signalSources)) {
            dispatchMain()
        }
    }

    func boot() {
        let image: KernelImage
        do {
            image = try kernelToBoot(options: options, atRestart: boots > 0)
        } catch {
            if boots == 0 {
                fail("\(error)", exitCode: 2)
            }
            writeStderr("malix-vm: error: \(error)\n")
            console.quit(code: 1)
        }
        do {
            let kernelURL: URL
            switch image.source {
            case .file(let url):
                kernelURL = url
            case .disk, .system:
                kernelURL = try writeKernelFile(image)
            }
            let configuration = try buildConfiguration(from: options, kernel: kernelURL, console: console,
                                                        rootOnDisk: image.rootIsTheDisk)
            let started = VZVirtualMachine(configuration: configuration, queue: .main)
            let watcher = VMDelegate(controller: self)
            started.delegate = watcher
            machine = started
            delegate = watcher
            boots += 1
            writeStderr("malix-vm: boot \(boots): kernel \(image.origin), "
                        + "sha256 \(image.sha256), \(image.data.count) bytes\n")
            view?.virtualMachine = started
            started.start { result in
                switch result {
                case .success:
                    break
                case .failure(let error):
                    fail("failed to start VM: \(error.localizedDescription)")
                }
            }
        } catch {
            if boots == 0 {
                fail("failed to configure VM: \(error.localizedDescription)")
            }
            writeStderr("malix-vm: error: failed to configure the machine again: "
                        + "\(error.localizedDescription)\n")
            console.quit(code: 1)
        }
    }

    // The kernel asked: this machine is stopped, and another is started,
    // from whatever kernel the disk holds now
    private func restartRequested() {
        guard !restarting, let running = machine else { return }
        restarting = true
        running.stop { _ in
            self.restarting = false
            self.machine = nil
            self.console.requestAnswered()
            self.boot()
        }
    }

    // The guest turned itself off, a poweroff: the window ends.  Only the
    // machine of the moment counts: a word from one that was stopped for a
    // restart is late, and not a poweroff.
    fileprivate func guestStopped(_ stopped: VZVirtualMachine) {
        guard !restarting, stopped === machine else { return }
        console.quit(code: 0)
    }

    fileprivate func guestStopped(_ stopped: VZVirtualMachine, withError error: Error) {
        guard stopped === machine else { return }
        writeStderr("malix-vm: VM stopped with error: \(error.localizedDescription)\n")
        console.quit(code: 1)
    }
}

private final class VMDelegate: NSObject, VZVirtualMachineDelegate {
    private weak var controller: MachineController?

    init(controller: MachineController) {
        self.controller = controller
        super.init()
    }

    func guestDidStop(_ virtualMachine: VZVirtualMachine) {
        controller?.guestStopped(virtualMachine)
    }

    func virtualMachine(_ virtualMachine: VZVirtualMachine, didStopWithError error: Error) {
        controller?.guestStopped(virtualMachine, withError: error)
    }
}

// The kernel read from a disk is written to a file for the boot loader,
// which takes a file: one per boot, taken away when the window ends.
private var kernelFiles: [URL] = []

private func writeKernelFile(_ image: KernelImage) throws -> URL {
    let url = FileManager.default.temporaryDirectory
        .appendingPathComponent("malix-vm-\(getpid())-\(kernelFiles.count + 1).img")
    try image.data.write(to: url, options: .atomic)
    kernelFiles.append(url)
    return url
}

private func takeKernelFilesAway() {
    for url in kernelFiles {
        try? FileManager.default.removeItem(at: url)
    }
}

// MARK: - VM Configuration

private func buildConfiguration(from options: Options, kernel kernelURL: URL,
                                console: ConsoleRelay, rootOnDisk: Bool) throws -> VZVirtualMachineConfiguration {
    let bootLoader = VZLinuxBootLoader(kernelURL: kernelURL)
    // An image has no time of its own in it: the kernel's clock counts from
    // epoch=<seconds> on the command line, so the machine is given the time
    // of the host as it starts.  A command line that names an epoch of its
    // own keeps it.
    var commandLine = options.cmdline
    if !commandLine.split(separator: " ").contains(where: { $0.hasPrefix("epoch=") }) {
        commandLine += " epoch=\(Int(Date().timeIntervalSince1970))"
    }
    // A system disk is the root of the system it boots: the kernel is told to
    // take the first partition of the first disk as /, where the tree is.  A
    // command line that names a root of its own keeps it.
    if rootOnDisk && !commandLine.split(separator: " ").contains(where: { $0.hasPrefix("root=") }) {
        commandLine += " root=vblk0p1"
    }
    bootLoader.commandLine = commandLine

    if let initrdPath = options.initrdPath {
        bootLoader.initialRamdiskURL = validateFileURL(path: initrdPath, label: "initrd image")
    }

    let config = VZVirtualMachineConfiguration()
    config.bootLoader = bootLoader
    config.platform = VZGenericPlatformConfiguration()

    let minCPUs = VZVirtualMachineConfiguration.minimumAllowedCPUCount
    let maxCPUs = VZVirtualMachineConfiguration.maximumAllowedCPUCount
    config.cpuCount = min(max(options.cpus, minCPUs), maxCPUs)

    let minMem = VZVirtualMachineConfiguration.minimumAllowedMemorySize
    let maxMem = VZVirtualMachineConfiguration.maximumAllowedMemorySize
    let (requestedBytes, overflow) = options.memoryMiB.multipliedReportingOverflow(by: 1024 * 1024)
    let clampedBytes = overflow ? maxMem : min(max(requestedBytes, minMem), maxMem)
    config.memorySize = clampedBytes

    // Virtio console serial port: the guest reads the terminal, and what it
    // writes goes through the console's relay to the terminal.
    let serialPort = VZVirtioConsoleDeviceSerialPortConfiguration()
    serialPort.attachment = VZFileHandleSerialPortAttachment(
        fileHandleForReading: FileHandle.standardInput,
        fileHandleForWriting: console.guestEnd
    )
    config.serialPorts = [serialPort]

    // Virtio entropy source.
    let entropyDevice: VZEntropyDeviceConfiguration = VZVirtioEntropyDeviceConfiguration()
    config.entropyDevices = [entropyDevice]

    // Optional virtio-gpu graphics device (1024x768 scanout; works headless too).
    if options.enableGpu {
        let scanout = VZVirtioGraphicsScanoutConfiguration(
            widthInPixels: guestScreenWidth,
            heightInPixels: guestScreenHeight
        )
        let graphicsDevice = VZVirtioGraphicsDeviceConfiguration()
        graphicsDevice.scanouts = [scanout]
        config.graphicsDevices = [graphicsDevice]
    }

    // Optional virtio-blk disk image(s).
    var storageDevices: [VZStorageDeviceConfiguration] = []
    for diskPath in options.diskPaths {
        let diskURL = validateFileURL(path: diskPath, label: "disk image")
        let attachment = try VZDiskImageStorageDeviceAttachment(url: diskURL, readOnly: false)
        storageDevices.append(VZVirtioBlockDeviceConfiguration(attachment: attachment))
    }
    config.storageDevices = storageDevices

    // Optional NAT virtio-net interface.
    if options.enableNet {
        let networkDevice = VZVirtioNetworkDeviceConfiguration()
        networkDevice.attachment = VZNATNetworkDeviceAttachment()
        config.networkDevices = [networkDevice]
    }

    // USB keyboard + pointing device: VZVirtualMachineView drives them in
    // --gui mode.  They are attached with --gpu too, so headless runs see
    // the same USB devices the guest's USB host controller driver enumerates.
    if options.enableGpu {
        config.keyboards = [VZUSBKeyboardConfiguration()]
        config.pointingDevices = [VZUSBScreenCoordinatePointingDeviceConfiguration()]
    }

    try config.validate()
    return config
}

// MARK: - GUI Window

// One AppKit window around the scanout: visible for --gui, kept off screen
// for --inject, whose synthesized events still need a view living in a
// window to be delivered through.  The machine is started once its window
// is there to show it, and a restart puts the next machine in the same view.
private func runAppWindow(controller: MachineController, injectActions: [InjectAction]) -> Never {
    MainActor.assumeIsolated {
        let options = controller.options
        let app = NSApplication.shared
        app.setActivationPolicy(options.enableGui ? .regular : .accessory)

        let view = VZVirtualMachineView()
        view.capturesSystemKeys = options.enableGui

        let window = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: guestScreenWidth, height: guestScreenHeight),
            styleMask: [.titled, .closable, .miniaturizable],
            backing: .buffered,
            defer: false
        )
        window.title = "Malix"
        window.contentView = view

        if options.enableGui {
            window.center()
            window.makeKeyAndOrderFront(nil)
            app.activate(ignoringOtherApps: true)
        }

        controller.show(in: view)
        controller.boot()

        if !injectActions.isEmpty {
            startInputReplay(view: view, window: window, actions: injectActions)
        }

        app.run()
    }
    exit(0)
}

// MARK: - Input Replay

private final class InputReplayState {
    var mouseLocation: NSPoint = .zero    // view coordinates
    var mouseDownButton = 0               // 0 none, 1 left, 2 right
}

// Deliver the parsed --inject actions the way a user's input arrives: AppKit
// events handed straight to VZVirtualMachineView, which turns keyDown /
// mouseDown / ... into USB HID reports for the VM's keyboard and pointer.
// The actions run on the main queue at their absolute times; when the script
// ends the VM keeps running as a normal headless guest.
// The replay's timers, kept for the life of the process: a dispatch source
// must not be released while it is still armed.
private var replayTimers: [DispatchSourceTimer] = []

private func startInputReplay(view: VZVirtualMachineView, window: NSWindow, actions: [InjectAction]) {
    guard !actions.isEmpty else { return }

    let state = InputReplayState()
    state.mouseLocation = NSPoint(x: view.bounds.midX, y: view.bounds.midY)

    writeStderr("malix-vm: replaying \(actions.count) input action(s)\n")
    let start = DispatchTime.now()
    // One timer per action.  asyncAfter does the same job, but the system
    // grants a timer a leeway of a twentieth of how far ahead it was armed,
    // and every action here is armed at once at the start: a replay ran that
    // far behind its script, 3 s late into a minute.  A leeway of a
    // millisecond keeps the schedule.
    for action in actions {
        let timer = DispatchSource.makeTimerSource(queue: .main)
        timer.schedule(deadline: start + action.time, repeating: .never, leeway: .milliseconds(1))
        timer.setEventHandler {
            perform(action, view: view, window: window, state: state)
            timer.cancel()
        }
        timer.resume()
        replayTimers.append(timer)
    }
}

private func perform(_ action: InjectAction, view: VZVirtualMachineView, window: NSWindow, state: InputReplayState) {
    switch action.kind {
    case .wait:
        break   // pacing only; nothing to deliver
    case .key(let text):
        for character in text {
            typeCharacter(character, view: view, window: window)
        }
    case .move(let x, let y):
        state.mouseLocation = viewLocation(x: x, y: y, in: view)
        let down = state.mouseDownButton
        let right = down == 2
        let dragged: NSEvent.EventType = right ? .rightMouseDragged : .leftMouseDragged
        let event = right
            ? rightPointerEvent(dragged, at: state.mouseLocation)
            : mouseEvent(down != 0 ? dragged : .mouseMoved, at: state.mouseLocation,
                         clickCount: 0, pressure: 0, window: window)
        guard let event else { return }
        if down == 0 {
            view.mouseMoved(with: event)
        } else if right {
            view.rightMouseDragged(with: event)
        } else {
            view.mouseDragged(with: event)
        }
    case .mouseDown(let button):
        state.mouseDownButton = button
        sendMouseButton(button == 2 ? .rightMouseDown : .leftMouseDown,
                        at: state.mouseLocation, view: view, window: window)
    case .mouseUp(let button):
        state.mouseDownButton = 0
        sendMouseButton(button == 2 ? .rightMouseUp : .leftMouseUp,
                        at: state.mouseLocation, view: view, window: window)
    case .click(let button):
        // A click is one action: button down then up in the same turn.
        state.mouseDownButton = button
        sendMouseButton(button == 2 ? .rightMouseDown : .leftMouseDown,
                        at: state.mouseLocation, view: view, window: window)
        state.mouseDownButton = 0
        sendMouseButton(button == 2 ? .rightMouseUp : .leftMouseUp,
                        at: state.mouseLocation, view: view, window: window)
    }
}

private func typeCharacter(_ character: Character, view: VZVirtualMachineView, window: NSWindow) {
    guard let plan = keyPlan(for: character) else { return }   // parser rejects unknown characters
    let modifiers: NSEvent.ModifierFlags = plan.needsShift ? .shift : []

    if plan.needsShift {
        // kVK_Shift, so the guest sees the modifier the way a real keyboard
        // reports it: its own down/up around the character.
        sendKeyEvent(.keyDown, keyCode: 0x38, characters: "", ignoringModifiers: "",
                     modifiers: .shift, view: view, window: window)
    }
    sendKeyEvent(.keyDown, keyCode: plan.keyCode,
                 characters: eventText(for: character),
                 ignoringModifiers: unshiftedText(for: character),
                 modifiers: modifiers, view: view, window: window)
    sendKeyEvent(.keyUp, keyCode: plan.keyCode,
                 characters: eventText(for: character),
                 ignoringModifiers: unshiftedText(for: character),
                 modifiers: modifiers, view: view, window: window)
    if plan.needsShift {
        sendKeyEvent(.keyUp, keyCode: 0x38, characters: "", ignoringModifiers: "",
                     modifiers: [], view: view, window: window)
    }
}

// What a real key event carries in `characters`: Return reports "\r", the
// rest report themselves.  The key code stays the routing signal; these only
// keep the event faithful.
private func eventText(for character: Character) -> String {
    character == "\n" ? "\r" : String(character)
}

private func unshiftedText(for character: Character) -> String {
    if let lower = character.lowercased().first, lower != character {
        return String(lower)
    }
    return String(character)
}

private func sendKeyEvent(_ type: NSEvent.EventType, keyCode: UInt16, characters: String,
                          ignoringModifiers: String, modifiers: NSEvent.ModifierFlags,
                          view: VZVirtualMachineView, window: NSWindow) {
    let event = NSEvent.keyEvent(
        with: type,
        location: .zero,
        modifierFlags: modifiers,
        timestamp: ProcessInfo.processInfo.systemUptime,
        windowNumber: window.windowNumber,
        context: nil,
        characters: characters,
        charactersIgnoringModifiers: ignoringModifiers,
        isARepeat: false,
        keyCode: keyCode
    )
    guard let event else {
        writeStderr("malix-vm: warning: could not synthesize a \(type) event\n")
        return
    }
    if type == .keyDown {
        view.keyDown(with: event)
    } else {
        view.keyUp(with: event)
    }
}

// The script's pixels count from the top-left corner of the guest screen;
// NSView coordinates count from the bottom-left unless the view is flipped.
private func viewLocation(x: Double, y: Double, in view: NSView) -> NSPoint {
    let point = NSPoint(x: CGFloat(x), y: CGFloat(y))
    guard !view.isFlipped else { return point }
    return NSPoint(x: point.x, y: max(0, view.bounds.height - point.y))
}

private func mouseEvent(_ type: NSEvent.EventType, at location: NSPoint,
                        clickCount: Int, pressure: Float, window: NSWindow) -> NSEvent? {
    NSEvent.mouseEvent(
        with: type,
        location: location,
        modifierFlags: [],
        timestamp: ProcessInfo.processInfo.systemUptime,
        windowNumber: window.windowNumber,
        context: nil,
        eventNumber: 0,
        clickCount: clickCount,
        pressure: pressure
    )
}

// NSEvent.mouseEvent makes every event a left-button one, whatever its type:
// the button number comes out 0, and the view goes by that number (a drag
// made that way while the right button is held comes out as a left one).  An
// event built from a CGEvent keeps its button.  It has no window, so its
// location counts from the bottom-left corner of the main display; the view
// reads that location as its own point either way, so the point is given to
// it as is.
private func rightPointerEvent(_ type: NSEvent.EventType, at location: NSPoint) -> NSEvent? {
    let mainHeight = NSScreen.screens.first?.frame.height ?? 0
    let point = CGPoint(x: location.x, y: mainHeight - location.y)
    let cgType: CGEventType
    switch type {
    case .rightMouseDown:
        cgType = .rightMouseDown
    case .rightMouseUp:
        cgType = .rightMouseUp
    default:
        cgType = .rightMouseDragged
    }
    guard let cg = CGEvent(mouseEventSource: nil, mouseType: cgType,
                           mouseCursorPosition: point, mouseButton: .right) else {
        return nil
    }
    return NSEvent(cgEvent: cg)
}

private func sendMouseButton(_ type: NSEvent.EventType, at location: NSPoint,
                             view: VZVirtualMachineView, window: NSWindow) {
    let left = type == .leftMouseDown || type == .leftMouseUp
    let isDown = type == .leftMouseDown || type == .rightMouseDown
    let event = left
        ? mouseEvent(type, at: location, clickCount: 1, pressure: isDown ? 1.0 : 0.0, window: window)
        : rightPointerEvent(type, at: location)
    guard let event else {
        writeStderr("malix-vm: warning: could not synthesize a \(type) event\n")
        return
    }
    if left {
        if isDown {
            view.mouseDown(with: event)
        } else {
            view.mouseUp(with: event)
        }
    } else if isDown {
        view.rightMouseDown(with: event)
    } else {
        view.rightMouseUp(with: event)
    }
}

// MARK: - Signal Handling

private func installSignalHandlers(for controller: MachineController) -> [DispatchSourceSignal] {
    var sources: [DispatchSourceSignal] = []
    var stopping = false

    for sig in [SIGINT, SIGTERM] {
        signal(sig, SIG_IGN)
        let source = DispatchSource.makeSignalSource(signal: sig, queue: .main)
        source.setEventHandler {
            let exitCode = Int32(128 + sig)
            guard !stopping, let vm = controller.machine, vm.canStop else {
                controller.console.quit(code: exitCode)
            }
            stopping = true
            vm.stop { _ in
                controller.console.quit(code: exitCode)
            }
        }
        source.resume()
        sources.append(source)
    }

    return sources
}

// MARK: - Main Entry Point

private func run() -> Never {
    let options = parseArguments(CommandLine.arguments)

    // --inject-dry-run never boots a VM: parse, print the schedule, exit.
    // It runs before any VM setup so it works as a pure parser unit test.
    if let dryRunPath = options.injectDryRunPath {
        dryRunInjectScript(at: dryRunPath)
        exit(0)
    }

    guard VZVirtualMachine.isSupported else {
        fail("Virtualization.framework is not supported on this host")
    }

    // Parse before the VM starts, so a bad script fails fast with exit code 2.
    var injectActions: [InjectAction] = []
    if let injectPath = options.injectScriptPath {
        injectActions = parseInjectScript(at: injectPath)
    }

    MachineController(options: options).run(injectActions: injectActions)
}

run()
