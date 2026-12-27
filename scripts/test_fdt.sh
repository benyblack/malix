#!/usr/bin/env bash
set -euo pipefail

cd /malix

CC="gcc"
if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
    CC="aarch64-linux-gnu-gcc"
fi

# 1. Verify freestanding kernel compilation with zero warnings
$CC -std=gnu11 -O2 -Wall -Wextra -Werror \
    -ffreestanding -nostdlib -nostartfiles -fno-pie -no-pie \
    -fno-stack-protector -mgeneral-regs-only -mno-outline-atomics \
    -Iinclude -Ikernel/include \
    -c kernel/fdt.c -o /tmp/fdt_freestanding.o
echo "[pass] kernel/fdt.c compiles cleanly freestanding (-Wall -Wextra -Werror)"

# 2. Build shared freestanding library for Python ctypes verification (no libc6-dev required)
$CC -std=gnu11 -O2 -Wall -Wextra -Werror \
    -ffreestanding -nostdlib -nostartfiles -fPIC -shared \
    -fno-stack-protector -mgeneral-regs-only -mno-outline-atomics \
    -Iinclude -Ikernel/include \
    kernel/fdt.c kernel/kstring.c -o /tmp/libfdt.so

# and the size the compiler gave struct fdt_board_info: the Python copy of
# the structure below must match it (a stale, smaller copy let the parser
# write past it and abort this test with a corrupted heap)
cat > /tmp/fdt_shim.c <<'EOF'
#include "fdt.h"
uint64_t fdt_test_board_info_size(void) { return sizeof(struct fdt_board_info); }
EOF
$CC -std=gnu11 -O2 -Wall -Wextra -Werror \
    -ffreestanding -nostdlib -nostartfiles -fPIC -shared \
    -fno-stack-protector -mgeneral-regs-only -mno-outline-atomics \
    -Iinclude -Ikernel/include \
    /tmp/fdt_shim.c -o /tmp/libfdt_shim.so

# 3. Dump real QEMU virt DTBs (EL1/hvc and EL2/smc)
qemu-system-aarch64 -M virt,gic-version=2,dumpdtb=/tmp/virt.dtb -smp 4 -m 128M -nic none
qemu-system-aarch64 -M virt,gic-version=2,virtualization=on,dumpdtb=/tmp/virt_el2.dtb -smp 4 -m 128M -nic none
echo "[pass] dumped real QEMU virt DTBs ($(stat -c%s /tmp/virt.dtb) bytes)"

# 4. Generate synthetic RPi4 DTB & validate all via ctypes calling compiled kernel/fdt.c
python3 - <<'PY'
import ctypes
import struct

FDT_MAGIC = 0xd00dfeed
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_END = 9

FDT_PSCI_NONE = 0
FDT_PSCI_HVC = 1
FDT_PSCI_SMC = 2

class FdtVirtioDev(ctypes.Structure):
    _fields_ = [
        ("base", ctypes.c_uint64),
        ("size", ctypes.c_uint64),
        ("irq", ctypes.c_uint32),
    ]

class FdtBoardInfo(ctypes.Structure):
    _fields_ = [
        ("valid", ctypes.c_bool),
        ("ram_base", ctypes.c_uint64),
        ("ram_size", ctypes.c_uint64),
        ("uart_base", ctypes.c_uint64),
        ("uart_irq", ctypes.c_uint32),
        ("uart_is_pl011", ctypes.c_bool),
        ("rtc_base", ctypes.c_uint64),
        ("gicd_base", ctypes.c_uint64),
        ("gicc_base", ctypes.c_uint64),
        ("gic_version", ctypes.c_uint32),
        ("num_cpus", ctypes.c_uint32),
        ("model", ctypes.c_char * 64),
        ("virtio", FdtVirtioDev * 32),
        ("num_virtio", ctypes.c_uint32),
        ("timer_irq", ctypes.c_uint32),
        ("psci_method", ctypes.c_uint32),
        ("has_spin_table", ctypes.c_bool),
        ("cpu_release_addr", ctypes.c_uint64 * 16),
        ("pci_ecam_base", ctypes.c_uint64),
        ("pci_mmio32_base", ctypes.c_uint64),
        ("pci_mmio64_base", ctypes.c_uint64),
        ("pci_irq_map", ctypes.c_uint32 * 32),
        ("sdhci_base", ctypes.c_uint64 * 2),
        ("sdhci_irq", ctypes.c_uint32 * 2),
        ("num_sdhci", ctypes.c_uint32),
        ("bootargs", ctypes.c_char * 256),
    ]

lib = ctypes.CDLL("/tmp/libfdt.so")
shim = ctypes.CDLL("/tmp/libfdt_shim.so")
shim.fdt_test_board_info_size.restype = ctypes.c_uint64
real_size = shim.fdt_test_board_info_size()
assert ctypes.sizeof(FdtBoardInfo) == real_size, (
    f"FdtBoardInfo above is {ctypes.sizeof(FdtBoardInfo)} bytes, struct fdt_board_info "
    f"is {real_size}: update the copy before the parser writes through it")
lib.fdt_valid.argtypes = [ctypes.c_void_p]
lib.fdt_valid.restype = ctypes.c_bool
lib.fdt_total_size.argtypes = [ctypes.c_void_p]
lib.fdt_total_size.restype = ctypes.c_uint32
lib.fdt_parse_board.argtypes = [ctypes.c_void_p, ctypes.POINTER(FdtBoardInfo)]
lib.fdt_parse_board.restype = ctypes.c_int

# Test 1: real QEMU virt DTB (EL1 -> psci=hvc)
virt_data = open("/tmp/virt.dtb", "rb").read()
virt_buf = ctypes.create_string_buffer(virt_data)
bi = FdtBoardInfo()
assert lib.fdt_valid(virt_buf), "virt DTB invalid"
assert lib.fdt_total_size(virt_buf) <= len(virt_data)
assert lib.fdt_parse_board(virt_buf, ctypes.byref(bi)) == 0
assert bi.valid
assert bi.bootargs == b"", bi.bootargs  # dumped without -append

print(f"[virt] model={bi.model.decode()!r} ram={hex(bi.ram_base)}+{bi.ram_size // (1024*1024)}M "
      f"cpus={bi.num_cpus} uart={hex(bi.uart_base)}(irq={bi.uart_irq},pl011={bi.uart_is_pl011}) "
      f"gicv{bi.gic_version}(d={hex(bi.gicd_base)},c={hex(bi.gicc_base)}) "
      f"timer={bi.timer_irq} psci={bi.psci_method} virtio={bi.num_virtio}")

assert bi.ram_base == 0x40000000
assert bi.ram_size == 128 * 1024 * 1024
assert bi.uart_base == 0x09000000
assert bi.uart_irq == 33
assert bi.uart_is_pl011 is True
assert bi.gicd_base == 0x08000000
assert bi.gicc_base == 0x08010000
assert bi.gic_version == 2
assert bi.num_cpus == 4
assert bi.timer_irq == 30
assert bi.psci_method == FDT_PSCI_HVC
assert bi.has_spin_table is False
assert bi.num_virtio == 32
bases = [bi.virtio[i].base for i in range(bi.num_virtio)]
irqs = [bi.virtio[i].irq for i in range(bi.num_virtio)]
assert min(bases) == 0x0a000000 and max(bases) == 0x0a003e00
assert min(irqs) == 48 and max(irqs) == 79
# QEMU virt PCIe interrupt-map swizzles bus 0 INTA across SPIs 3..6 -> INTIDs 35..38
assert [bi.pci_irq_map[d] for d in range(8)] == [35, 36, 37, 38, 35, 36, 37, 38], [bi.pci_irq_map[d] for d in range(8)]
assert bi.num_sdhci == 0, f"virt DTB unexpectedly lists {bi.num_sdhci} SDHCI controllers"
# the clock of the machine, a PL031, where the virt machine puts it
assert bi.rtc_base == 0x09010000, hex(bi.rtc_base)
print("[pass] QEMU virt DTB (hvc + PCI interrupt-map + PL031 clock) assertions passed")

# Test 1b: real QEMU virt DTB with virtualization=on (EL2 -> psci=smc)
virt_el2_data = open("/tmp/virt_el2.dtb", "rb").read()
virt_el2_buf = ctypes.create_string_buffer(virt_el2_data)
bi_el2 = FdtBoardInfo()
assert lib.fdt_parse_board(virt_el2_buf, ctypes.byref(bi_el2)) == 0
assert bi_el2.psci_method == FDT_PSCI_SMC
assert bi_el2.timer_irq == 30
assert bi_el2.rtc_base == 0x09010000, hex(bi_el2.rtc_base)
print("[pass] QEMU virt DTB (virtualization=on, smc) assertions passed")

# Test 2: synthetic RPi4 DTB with /soc ranges translation, spin-table, and /timer
strings = bytearray()
str_map = {}
def add_str(s: str) -> int:
    if s not in str_map:
        str_map[s] = len(strings)
        strings.extend(s.encode("ascii") + b"\x00")
    return str_map[s]

struct_buf = bytearray()
def align4(b: bytearray) -> None:
    while len(b) % 4 != 0:
        b.append(0)
def begin_node(name: str) -> None:
    struct_buf.extend(struct.pack(">I", FDT_BEGIN_NODE))
    struct_buf.extend(name.encode("ascii") + b"\x00")
    align4(struct_buf)
def end_node() -> None:
    struct_buf.extend(struct.pack(">I", FDT_END_NODE))
def prop(name: str, data: bytes) -> None:
    struct_buf.extend(struct.pack(">III", FDT_PROP, len(data), add_str(name)))
    struct_buf.extend(data)
    align4(struct_buf)
def u32(*vals: int) -> bytes:
    return struct.pack(f">{len(vals)}I", *vals)
def u64(*vals: int) -> bytes:
    return struct.pack(f">{len(vals)}Q", *vals)

begin_node("")
prop("model", b"Raspberry Pi 4 Model B\x00")
prop("#address-cells", u32(2))
prop("#size-cells", u32(1))
begin_node("memory@0")
prop("device_type", b"memory\x00")
prop("reg", u32(0, 0, 0x3b400000))
end_node()
begin_node("cpus")
prop("#address-cells", u32(1))
prop("#size-cells", u32(0))
for i in range(4):
    begin_node(f"cpu@{i}")
    prop("device_type", b"cpu\x00")
    prop("reg", u32(i))
    prop("enable-method", b"spin-table\x00")
    prop("cpu-release-addr", u64(0xd8 + 8 * i))
    end_node()
end_node()
begin_node("timer")
prop("compatible", b"arm,armv8-timer\x00")
prop("interrupts", u32(1, 13, 0xf08, 1, 14, 0xf08, 1, 11, 0xf08, 1, 10, 0xf08))
end_node()
begin_node("soc")
prop("#address-cells", u32(1))
prop("#size-cells", u32(1))
prop("ranges",
     u32(0x7e000000, 0, 0xfe000000, 0x01800000) +
     u32(0x40000000, 0, 0xff800000, 0x00800000))
begin_node("serial@7e201000")
prop("compatible", b"arm,pl011\x00arm,primecell\x00")
prop("reg", u32(0x7E201000, 0x1000))
prop("interrupts", u32(0, 121, 4))
prop("status", b"okay\x00")
end_node()
begin_node("mmc@7e300000")
prop("compatible", b"brcm,bcm2711-emmc\x00brcm,bcm2835-sdhci\x00brcm,sdhci-iproc\x00")
prop("reg", u32(0x7E300000, 0x100))
prop("interrupts", u32(0, 126, 4))
end_node()
begin_node("interrupt-controller@40041000")
prop("compatible", b"arm,gic-400\x00")
prop("reg", u32(0x40041000, 0x1000, 0x40042000, 0x2000))
end_node()
end_node()
end_node()
struct_buf.extend(struct.pack(">I", FDT_END))

rsvmap = b"\x00" * 16
hdr_size = 40
off_struct = hdr_size + len(rsvmap)
off_strings = off_struct + len(struct_buf)
total = off_strings + len(strings)
hdr = struct.pack(">10I", FDT_MAGIC, total, off_struct, off_strings, hdr_size,
                  17, 16, 0, len(strings), len(struct_buf))
rpi_buf = ctypes.create_string_buffer(bytes(hdr + rsvmap + struct_buf + strings))

bi2 = FdtBoardInfo()
assert lib.fdt_valid(rpi_buf)
assert lib.fdt_parse_board(rpi_buf, ctypes.byref(bi2)) == 0
print(f"[rpi4] model={bi2.model.decode()!r} ram={hex(bi2.ram_base)}+{hex(bi2.ram_size)} "
      f"cpus={bi2.num_cpus} uart={hex(bi2.uart_base)}(irq={bi2.uart_irq},pl011={bi2.uart_is_pl011}) "
      f"gicv{bi2.gic_version}(d={hex(bi2.gicd_base)},c={hex(bi2.gicc_base)}) "
      f"timer={bi2.timer_irq} spin_table={bi2.has_spin_table}")

assert bi2.ram_base == 0x0
assert bi2.uart_base == 0xfe201000
assert bi2.uart_irq == 153
assert bi2.uart_is_pl011 is True
assert bi2.gicd_base == 0xff841000
assert bi2.gicc_base == 0xff842000
assert bi2.gic_version == 2
assert bi2.num_cpus == 4
assert bi2.timer_irq == 30
assert bi2.psci_method == FDT_PSCI_NONE
assert bi2.has_spin_table is True
assert [bi2.cpu_release_addr[i] for i in range(4)] == [0xd8, 0xe0, 0xe8, 0xf0]
assert bi2.num_sdhci == 1, f"RPi4 DTB: expected 1 SDHCI controller, got {bi2.num_sdhci}"
assert bi2.sdhci_base[0] == 0xfe300000, hex(bi2.sdhci_base[0])
assert bi2.sdhci_irq[0] == 158, bi2.sdhci_irq[0]  # GIC SPI 126 + 32
assert bi2.rtc_base == 0, hex(bi2.rtc_base)  # the Pi 4 names no clock
print("[pass] RPi4 ranges, timer, spin-table, and EMMC SDHCI assertions passed")

# Test 3: synthetic Apple Virtualization.framework DTB (GICv3, PCI ECAM + MMIO32/64, hypervisor model, no PL011)
strings3 = bytearray()
str_map3 = {}
def add_str3(s: str) -> int:
    if s not in str_map3:
        str_map3[s] = len(strings3)
        strings3.extend(s.encode("ascii") + b"\x00")
    return str_map3[s]

st3 = bytearray()
def begin_node3(name: str) -> None:
    st3.extend(struct.pack(">I", FDT_BEGIN_NODE))
    st3.extend(name.encode("ascii") + b"\x00")
    align4(st3)
def end_node3() -> None:
    st3.extend(struct.pack(">I", FDT_END_NODE))
def prop3(name: str, data: bytes) -> None:
    st3.extend(struct.pack(">III", FDT_PROP, len(data), add_str3(name)))
    st3.extend(data)
    align4(st3)

begin_node3("")
prop3("#address-cells", u32(2))
prop3("#size-cells", u32(2))
begin_node3("hypervisor")
prop3("compatible", b"apple,virtualization-generic-platform\x00")
end_node3()
begin_node3("chosen")
prop3("bootargs", b"console=hvc0 desktop\x00")
end_node3()
begin_node3("memory@70000000")
prop3("device_type", b"memory\x00")
prop3("reg", u64(0x70000000, 0x08000000))
end_node3()
begin_node3("cpus")
prop3("#address-cells", u32(2))
prop3("#size-cells", u32(0))
for i in range(2):
    begin_node3(f"cpu@{i}")
    prop3("device_type", b"cpu\x00")
    prop3("reg", u64(i))
    prop3("enable-method", b"psci\x00")
    end_node3()
end_node3()
begin_node3("psci")
prop3("compatible", b"arm,psci-0.2\x00")
prop3("method", b"hvc\x00")
end_node3()
begin_node3("timer")
prop3("compatible", b"arm,armv8-timer\x00")
prop3("interrupts", u32(1, 13, 0xF08, 1, 14, 0xF08, 1, 11, 0xF08, 1, 10, 0xF08))
end_node3()
begin_node3("intc@10000000")
prop3("compatible", b"arm,gic-v3\x00")
prop3("phandle", u32(1))
prop3("#address-cells", u32(2))
prop3("#interrupt-cells", u32(3))
prop3("reg", u64(0x10000000, 0x10000, 0x10010000, 0x40000))
end_node3()
begin_node3("pcie@40000000")
prop3("compatible", b"pci-host-ecam-generic\x00")
prop3("#address-cells", u32(3))
prop3("#size-cells", u32(2))
prop3("#interrupt-cells", u32(1))
prop3("reg", u64(0x40000000, 0x10000000))
prop3("ranges",
      u32(0x01000000, 0, 0x6FFF0000, 0, 0x6FFF0000, 0, 0x10000) +
      u32(0x02000000, 0, 0x50000000, 0, 0x50000000, 0, 0x1FFF0000) +
      u32(0x43000000, 1, 0x00000000, 1, 0x00000000, 0, 0x40000000))
prop3("interrupt-map-mask", u32(0xF800, 0, 0, 0x7))
imap3 = bytearray()
for dev in range(32):
    imap3.extend(u32(dev << 11, 0, 0, 1, 1, 0, 0, 0, 32 + dev, 4))
prop3("interrupt-map", bytes(imap3))
end_node3()
end_node3()
st3.extend(struct.pack(">I", FDT_END))

off_struct3 = hdr_size + len(rsvmap)
off_strings3 = off_struct3 + len(st3)
total3 = off_strings3 + len(strings3)
hdr3 = struct.pack(">10I", FDT_MAGIC, total3, off_struct3, off_strings3, hdr_size,
                   17, 16, 0, len(strings3), len(st3))
vz_buf = ctypes.create_string_buffer(bytes(hdr3 + rsvmap + st3 + strings3))

bi3 = FdtBoardInfo()
assert lib.fdt_valid(vz_buf)
assert lib.fdt_parse_board(vz_buf, ctypes.byref(bi3)) == 0
print(f"[applevz] model={bi3.model.decode()!r} ram={hex(bi3.ram_base)}+{hex(bi3.ram_size)} "
      f"cpus={bi3.num_cpus} uart={hex(bi3.uart_base)}(pl011={bi3.uart_is_pl011}) "
      f"gicv{bi3.gic_version}(d={hex(bi3.gicd_base)},r={hex(bi3.gicc_base)}) "
      f"pci=(ecam={hex(bi3.pci_ecam_base)},m32={hex(bi3.pci_mmio32_base)},m64={hex(bi3.pci_mmio64_base)})")

assert bi3.model.decode() == "apple,virtualization-generic-platform"
assert bi3.bootargs == b"console=hvc0 desktop", bi3.bootargs
assert bi3.ram_base == 0x70000000 and bi3.ram_size == 0x08000000
assert bi3.uart_base == 0 and bi3.uart_is_pl011 is False
assert bi3.rtc_base == 0, hex(bi3.rtc_base)  # this tree of the machine names no clock
assert bi3.gic_version == 3 and bi3.gicd_base == 0x10000000 and bi3.gicc_base == 0x10010000
assert bi3.num_cpus == 2 and bi3.timer_irq == 30 and bi3.psci_method == FDT_PSCI_HVC
assert bi3.pci_ecam_base == 0x40000000
assert bi3.pci_mmio32_base == 0x50000000
assert bi3.pci_mmio64_base == 0x100000000
assert [bi3.pci_irq_map[d] for d in range(32)] == [64 + d for d in range(32)], [bi3.pci_irq_map[d] for d in range(8)]
print("[pass] Apple VZ GICv3, PCI ECAM/ranges/interrupt-map, hypervisor model, and no-PL011 assertions passed")
print("All FDT tests passed!")
PY
