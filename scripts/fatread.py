"""A FAT12/16/32 filesystem as the host reads it: what is in the root
directory, and a file out of it.  Written to be independent of the kernel's
driver, so that what the kernel wrote is read here by something else, and
of mtools, which every computer does not have."""
import struct

SECTOR = 512


class Fat:
    def __init__(self, data: bytes):
        self.d = data
        bs = data
        self.bps = struct.unpack_from("<H", bs, 11)[0]
        self.spc = bs[13]
        self.reserved = struct.unpack_from("<H", bs, 14)[0]
        self.nfats = bs[16]
        self.root_entries = struct.unpack_from("<H", bs, 17)[0]
        t16 = struct.unpack_from("<H", bs, 19)[0]
        f16 = struct.unpack_from("<H", bs, 22)[0]
        f32 = struct.unpack_from("<I", bs, 36)[0]
        self.fat_size = f16 or f32
        total = t16 or struct.unpack_from("<I", bs, 32)[0]
        self.root_cluster = struct.unpack_from("<I", bs, 44)[0] if not f16 else 0
        root_secs = (self.root_entries * 32 + 511) // 512
        self.first_data = self.reserved + self.nfats * self.fat_size + root_secs
        self.total_clusters = (total - self.first_data) // self.spc
        if self.total_clusters > 65525:
            self.bits = 32
        elif self.total_clusters > 4085:
            self.bits = 16
        else:
            self.bits = 12
        self.fat_off = self.reserved * 512
        self.root_off = (self.reserved + self.nfats * self.fat_size) * 512

    def entry(self, c):
        if self.bits == 12:
            o = c + c // 2
            v = self.d[self.fat_off + o] | (self.d[self.fat_off + o + 1] << 8)
            return (v >> 4) if c & 1 else (v & 0xFFF)
        if self.bits == 16:
            return struct.unpack_from("<H", self.d, self.fat_off + 2 * c)[0] & 0xFFFF
        return struct.unpack_from("<I", self.d, self.fat_off + 4 * c)[0] & 0x0FFFFFFF

    def fat_copy(self, i):
        off = (self.reserved + i * self.fat_size) * 512
        return self.d[off:off + self.fat_size * 512]

    def chain(self, c):
        eoc = {12: 0xFF8, 16: 0xFFF8, 32: 0x0FFFFFF8}[self.bits]
        out = []
        while 2 <= c < self.total_clusters + 2:
            out.append(c)
            v = self.entry(c)
            if v >= eoc:
                break
            c = v
        return out

    def cluster_data(self, c):
        off = (self.first_data + (c - 2) * self.spc) * 512
        return self.d[off:off + self.spc * 512]

    def dir_bytes(self):
        if self.root_cluster:
            return b"".join(self.cluster_data(c) for c in self.chain(self.root_cluster))
        return self.d[self.root_off:self.root_off + self.root_entries * 32]

    def ls(self):
        """the names of the root directory with their sizes and first clusters"""
        blob = self.dir_bytes()
        out = []
        lfn = {}
        for i in range(0, len(blob) - 31, 32):
            e = blob[i:i + 32]
            if e[0] == 0:
                break
            if e[0] == 0xE5:
                lfn = {}
                continue
            attr = e[11]
            if attr == 0x0F:
                seq = e[0] & 0x1F
                cks = e[13]
                chars = e[1:11] + e[14:26] + e[28:32]
                lfn[(cks, seq)] = chars
                continue
            if attr & 0x08:
                continue
            cks = 0
            for ch in e[:11]:
                cks = (((cks << 7) | (cks >> 1)) + ch) & 0xFF
            name = None
            if any(k[0] == cks for k in lfn):
                seqs = sorted(k[1] for k in lfn if k[0] == cks)
                raw = b"".join(lfn[(cks, s)] for s in seqs)
                text = raw.decode("utf-16-le")
                text = text.split("\0", 1)[0].rstrip("\uffff")
                name = text
            if name is None:
                base = e[:8].decode().rstrip()
                ext = e[8:11].decode().rstrip()
                if e[12] & 0x08:
                    base = base.lower()
                if e[12] & 0x10:
                    ext = ext.lower()
                name = base + ("." + ext if ext else "")
            size = struct.unpack_from("<I", e, 28)[0]
            cl = struct.unpack_from("<H", e, 26)[0] | (struct.unpack_from("<H", e, 20)[0] << 16)
            out.append((name, size, cl, attr))
            lfn = {}
        return out

    def read(self, name):
        for n, size, cl, attr in self.ls():
            if n.lower() == name.lower():
                data = b"".join(self.cluster_data(c) for c in self.chain(cl)) if cl else b""
                return data[:size]
        return None

    def free_count(self):
        eoc = {12: 0xFF8, 16: 0xFFF8, 32: 0x0FFFFFF8}[self.bits]
        return sum(1 for c in range(2, self.total_clusters + 2) if self.entry(c) == 0)
