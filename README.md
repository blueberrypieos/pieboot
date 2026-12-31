# pieboot

A small boot shim that lets xnu boot from a Linux-style boot path (Raspberry
Pi firmware, U-Boot or QEMU `-kernel`) or from UEFI. xnu expects a different
contract:

- entry at EL1 with the MMU off;
- `x0` = the physical address of `boot_args`;
- an xnu flattened device tree (ADT).

`pieboot.bin` carries a Linux arm64 `Image` header, so firmware loads it like
a Linux kernel and passes the FDT in `x0`. The same file has a PE header, so
UEFI firmware starts it as a program; see [UEFI](#uefi). The xnu kernel comes from the
initrd, either as a bare Mach-O or as a pieboot bundle.

## Build

```bash
make
```

This builds `pieboot.bin` with clang-20 and ld.lld-20 (Ubuntu's `clang-20`,
`lld-20` and `llvm-20` packages). It is position-independent and relocates
itself. pieboot runs with the MMU off, so every access is to Device memory,
where an unaligned access faults. It is built with `-mstrict-align` for that.

`make test` runs the kernel's placement (`place.c`) and the VOP2 overlay's
layer selection (`vop2ovl.c`) on the build host, through `place-test.c`'s
layouts and `vop2ovl-test.c`'s cases.

## What it does

1. Parses the FDT. It looks up the console (`stdout-path` or the first
   `arm,pl011`; a DesignWare or 16550 UART, `snps,dw-apb-uart` or
   `ns16550a`, with its `reg-shift` and `reg-io-width`, if `stdout-path`
   names one), the first `/memory` range, the initrd from
   `/chosen linux,initrd-*`, the timebase from `CNTFRQ_EL0`, and the boot
   CPU's MPIDR.
2. Loads the Mach-O kernel as low in the first RAM range as it fits, with
   what follows it (step 4): above pieboot itself (whose PSCI service and
   secondary-CPU entry stay in use), every `/memreserve/` entry there,
   32 MB (below that, xnu's mapping of its physical aperture wraps) and
   the display pool (below), and clear of the FDT, the initrd and the
   framebuffer. xnu manages RAM only
   from the kernel's physical base up, so RAM below it is lost; the FDT
   and the initrd may lie above it, as on the Pi 4 and Pi 5, whose
   firmware leaves them just below `0x2F000000`, and become free memory
   once the kernel runs (pieboot has copied what it needs from them).
   With the default pools starting at 8 MB, the kernel typically starts
   at 112 MB on the Pi 4 and 80 MB on the Pi 5. Without a pool it can
   start at 48 MB. The base is congruent to the kernel's virtual base
   modulo 32 MB, since the kernel's bootstrap page tables map it with
   L2 blocks.
   On Allwinner H700, H616 and H618 boards, RAM starts at `0x40000000`,
   above the devices. There pieboot takes out of RAM the BL31 window
   `0x40000000` to `0x40040000`, every enabled `/reserved-memory` range
   and every `/memreserve/` entry outside the FDT and the initrd, each
   rounded out to 16 KB. A range inside RAM becomes a `dram-hole`, and one
   at an end trims RAM. The 32 MB floor counts from the first RAM range's
   base. pieboot tries the remaining RAM ranges in order. Above the
   image it keeps a thirty-second of the RAM span free in the same range
   for the kernel's bootstrap allocations, as it does below a
   framebuffer. It refuses a layout that cannot fit the image with that
   guard. It also
   refuses more than four DRAM holes, including any framebuffer hole.
   A framebuffer that touches a hole merges with it. RAM outside
   `0x40000000` to `0x80000000` is refused.
3. Builds the ADT:
   - **`/chosen`:** `dram-base`, `dram-size`, a 256-byte `random-seed`, and
     the `memory-map` `RAMDisk` entry.
   - **`/cpus`:** `cpuN` nodes with `reg` = MPIDR.
   - **`/defaults`:** `serial-device`.
   - **`/arm-io`:** every FDT device. Its `ranges` base is the lowest device
     address, and `reg` values become `{u64 offset, u64 size}` pairs relative
     to it, translated through any buses in between. Those buses (such as
     the Pi 4's `emmc2bus`) get an empty `ranges`, a 1:1 map for
     `IODTResolveAddressing`; their FDT map stays as `fdt,ranges`.
   - **Interrupt properties** (`interrupts`, `interrupt-parent`,
     `#interrupt-cells`, `interrupt-map`, `interrupt-map-mask`) are converted
     to native byte order.
   - **`interrupt-parent`** is written out explicitly wherever the FDT
     inherits it, because IOKit doesn't follow FDT inheritance.
   - **Other properties** keep their FDT (big-endian) encoding.
   - **Long names:** the ADT holds property names of up to 31 characters.
     A property with a name of 32 to 255 characters is written as
     `pieboot,long,N`, N counting from 0 in its node, and its value is the
     name, a NUL, then the property's value. The kernel's IODeviceTreeAlloc
     gives it back its name. A property with a longer name, or one whose
     name starts with `pieboot,long,`, is left out with a message.
4. Places the DT, RAM disk (a copy) and `boot_args` after the kernel. The command
   line is FDT `bootargs` plus the bundle's `bootargs`. The RAM disk is
   padded with zeroes to a 16 KB multiple, because memdev counts whole pages.
5. Drops from EL2 to EL1 (`HCR_EL2.RW`, timer access, `CNTVOFF` = 0, no
   PMU or debug traps in `MDCR_EL2`) and enters the kernel. With a GICv3,
   `ICC_SRE_EL2` lets EL1 use the GIC's system registers. Each CPU leaves
   `VBAR_EL2` and an EL2 stack behind for the PSCI service below. A trap to
   EL2 other than a PSCI call is reported, and its instruction is skipped.

Other details of the converted tree:

- **GIC interrupts**, a GICv2's or a GICv3's with three-cell specifiers,
  become one cell each, the GIC interrupt ID (SPI n →
  n + 32, PPI n → n + 16), and the GIC's `#interrupt-cells` becomes 1.
  IOKit's interrupt controllers take the first specifier cell as the vector
  number, as in xnu's usual device trees. A device with one of a GICv3's
  extended interrupts gets no interrupts.
  On the MT8189 pieboot also takes four-cell GICv3 specifiers. It skips
  the last cell, the PPI partition, including for the PMU.
- **CPU nodes** carry an interrupt, since `AppleARMSMP` requires one on
  every CPU nub: the PMU's, from an `arm,armv8-pmuv3` or
  `arm,cortex-a72-pmu` node, else PPI 7, interrupt ID 23.
- **`/chosen`** also gets:
  - `pieboot,secondary-entry`: the EL2→EL1 trampoline for PSCI `CPU_ON`;
  - the NVRAM geometry (`nvram-bank-size`/`-count`/`current-bank`; NVRAM
    starts empty and lives in RAM);
  - `kernel-ctrr-to-be-enabled` = 0, since there is no CTRR;
  - `pieboot,ramcons` gives the kernel the RAM console's
    `{u64 base, u64 size}` when one is in use.
  - `pieboot,image`, `pieboot,fdt`, `pieboot,initrd` and, when the FDT has
    any, `pieboot,memreserve`: where pieboot itself, the firmware's FDT and
    initrd and its `/memreserve/` entries were, as `{u64 base, u64 size}`
    pairs, for the record (`ioreg -p IODeviceTree -n chosen`).
- **`/options`** is added, empty; IOKit publishes NVRAM there.
- **Display pool:** RAM set aside for the buffers a display scans out,
  which the IOSurface kext (1.3 and later) hands out. By default it is
  96 MB on the BCM2711, 64 MB on the BCM2712 and MT8189, and 24 MB on
  RK3566, H700, H616 and H618 boards. Other boards get none. `pieboot.dmapool=SIZE` sets the
  size. Without it, wired pages scattered through the low GB leave xnu's
  contiguous allocator no 4K buffer's run there minutes after a boot, and
  soon no 1080p one. On the other boards scan-out allocations fail the same
  way after hours. It lies low in the
  first RAM range, in the lowest gap above pieboot that holds it on a 2 MB
  boundary. It avoids the framebuffer, fixed ranges of enabled
  `/reserved-memory` nodes and `/memreserve/` entries. It may cover the FDT
  and the initrd and entries that reserve only those files. The kernel
  goes above the pool, so the VM never has it. pieboot compares layouts
  with and without the pool. To keep the pool, the kernel, device tree
  and RAM disk must still fit. The kernel must start in the lower half
  of the first RAM range. Its base may rise by at most the pool size
  rounded up to a multiple of 32 MB. If pieboot drops the pool, it logs why.
  Otherwise it publishes the pool as
  `/chosen pieboot,display-pool` (`{u64 base, u64 size}`) and as a
  write-combined `/defaults pmap-io-ranges` entry (`{u64 base, u64 size,
  u32 wimg, u32 signature}`: `VM_WIMG_WCOMB`, `'DPOL'`): xnu maps memory
  it does not manage as a device's whatever cache mode IOKit asks for,
  unless such an entry says otherwise, and those entries must lie outside
  the memory it manages (so the pool cannot be a DRAM hole above the
  kernel). The pool must lie within the display's reach. That is the
  first 1 GB on the BCM2711, 2 GB on H700, H616 and H618 boards, and
  4 GB on the BCM2712, RK3566 and MT8189.
- **`pieboot,dma-ranges`**, on a device whose bus reaches RAM at other
  addresses than the CPU's: the FDT `dma-ranges` of every bus level above
  it, composed, as `{u64 CPU address, u64 bus address, u64 size}` triples.
- **`pieboot,bus-reg`**, on a device with `reg` ranges the CPU cannot reach
  (the BCM2712 MIP's MSI doorbell is a PCI address): all of its `reg`
  ranges as `{u64 address on the parent bus, u64 size}`. `reg` keeps only
  those the CPU can reach.
- **`pieboot,i2c-bus`**, **`pieboot,spi-bus`** and **`pieboot,serial-index`**,
  on a device that an FDT `/aliases` entry `i2cN`, `spiN` or `serialN`
  names: N, as a u32. The kernel names buses and serial ports by them.
- **Panic region:** the top 512 KB of the last RAM range is kept out of
  the kernel's memory and published as `/pram` `reg` with
  `/chosen/embedded-panic-log-size`, where xnu looks for it. The kernel
  writes its panic log there, and since RAM survives a warm reset, pieboot
  prints the previous boot's panic log when it finds one. It leaves the
  log in place: the kernel copies it out for user space and clears the
  region. `dram-size` covers the region, so the kernel maps it as normal
  memory: mapped as a device, the packed panic header's unaligned fields
  faulted and panics printed nothing.
- **RAM:** all `/memory` ranges are merged. The kernel manages the span from
  the first to the last, and the gaps (the VideoCore carve-out, the
  peripheral window on 8 GB boards) go to `/chosen/dram-holes` as
  `{u64 base, u64 size}` pairs. The kernel keeps holes out of the VM and the
  physical aperture, and maps them only as I/O (the framebuffer lives in
  one). `pieboot.addmem=BASE,SIZE` in the boot-args adds a range the
  firmware does not report: QEMU's `raspi4b` describes only the first bank
  of its 2 GB.

## PSCI for spin-table boards

The Pi 4's stock armstub (and QEMU's `raspi4b`) offers no PSCI; secondary
cores wait on spin tables. When the FDT has no PSCI node and the shim runs
at EL2, `psci.c` serves PSCI 0.2 itself over `hvc`, and the ADT gets an
`/arm-io/psci` node with `method = "hvc"`:

- `PSCI_VERSION` returns 0.2.
- `CPU_ON` releases the target core's spin table to `pieboot_spin_entry`,
  which jumps to the requested entry with `x0` = the context ID.
- `SYSTEM_RESET` uses the BCM2835 PM watchdog.
- `SYSTEM_OFF` parks the CPU.

With firmware PSCI (TF-A, QEMU virt) the shim stays out of the way.

## Framebuffer

pieboot uses the firmware's `simple-framebuffer` (32 or 16 bpp). On
Raspberry Pi boards without one (`brcm,bcm2835-mbox` in the FDT), `mbox.c`
asks the VideoCore firmware for a 32 bpp framebuffer at the current display
size, or 1024×768 when none is reported. The kernel gets it in
`boot_args.Video`.

On RK3566 and RK3568 boards without one, pieboot lights a built-in DSI
panel first, below, also with an HDMI display connected. HDMI then stays
as it was found, for the system to start. `pieboot.hdmi=on`, or any other
word but `off`, brings the boot text to HDMI and leaves the panel dark.
Without a panel, or when the panel does not come up, `rkdisplay.c` brings
HDMI up itself when a display is connected:

- **Mode:** 640x480 at 60 Hz, sent as DVI. `pieboot.hdmi=` picks another.
- **Path:** HPLL makes the pixel clock. The VOP2's video port 0 scans out
  one window, Esmart0, or Smart0 when another video port shows Esmart0.
  The DesignWare HDMI TX and its PHY, `dwhdmi.c`, send the picture.
- **Framebuffer:** 32 bpp, cleared, at the top of RAM just below the panic
  region. pieboot adds a `simple-framebuffer` node for it under `/chosen`,
  uses it as any other, and keeps it out of the kernel's memory. The last
  RAM range must end within the first 4 GB, as the VOP2's window address
  has 32 bits.
- **No display:** when the PHY sees no hot-plug signal within 20 ms,
  pieboot leaves the hardware as it found it.
- **Failure:** when HDMI does not come up, pieboot puts the VOP2's
  settings, the clocks, HPLL and the power domain back as it found them,
  and boots on without HDMI.
- **Steps:** with `-v` or `pieboot.hdmi=probe`, pieboot prints each step
  before it starts, with the state of the clocks, resets and power domain.
  A RAM console then shows where a hang happened.
- **Other video ports:** their windows keep their video port and their order.
- **Not done:** EDID, hot plug after boot, audio, and outputs other than
  HDMI.

On those boards, unless `pieboot.hdmi=` asks for HDMI, `rkdsi.c` brings
up a DSI panel that the device tree puts on video port 1, such as the
Anbernic RG353V's and the Miyoo Flip's:

- **Panel data:** `pie,panel-*` nodes under the panel's node give each
  panel the board may have: its ID, modes, link and init list. On the
  RG353V, U-Boot adds them with an overlay before it starts pieboot; the
  Flip's device tree has them. pieboot reads the panel's ID with DCS 0x04.
  The reply must begin with the chosen node's `pie,id`, of 1 to 3 bytes.
  Matching compares only the bytes of `pie,id`.
  Panel commands require `lp-commands`; HS commands are untested.
- **Panel data without an ID:** one usable node may leave out `pie,id`.
  pieboot uses it when no node's ID matches the reply. Two such nodes are
  refused before pieboot touches the hardware, and the message names both.
  All panel data is then left out.
  When the read completes, pieboot adds the reply to the panel's node as
  `pie,id-read`, for the kernel's device tree. The DSI host gives the
  reply in whole words, and pieboot keeps at most 3 bytes. For a reply
  shorter than 3 bytes, the rest is what the host's word holds. An empty
  reply gives an empty `pie,id-read`.
  When the read fails, pieboot resets the DSI host before it sends the
  init list. If the host stays busy, the panel is left dark.
- **Init list:** `pie,init` holds DCS and generic writes. By default
  pieboot sends sleep out and display on after it. `pie,init-complete`
  says that the list sends them itself, in its own order. pieboot then
  sends neither. It is an empty property, and a value is refused.
  `pie,init-delays` has one byte for each packet. Each byte is the
  milliseconds to wait after that packet.
- **Waits:** `pie,reset-ms`, `pie,init-ms` and `pie,enable-ms` are
  optional. Each is one cell of milliseconds, at most 1000. pieboot turns
  the supply on and waits 20 ms. It brings the link up and waits
  `pie,reset-ms`, 20 by default. It releases the reset and waits
  `pie,init-ms`, 120 by default. Then it reads the ID. These two waits
  come before the panel is known, so pieboot takes the longest of all
  usable nodes. Once video runs, pieboot waits the chosen node's
  `pie,enable-ms`, 0 by default, and turns the backlight on.
- **Lane rate:** `pie,dsi-lane-kbps` is one cell, 333000 by default.
  pieboot has D-PHY settings for 333000 and 426000. A node with another
  rate is left out. The rate is 24 MHz times the feedback divider, divided
  by the predivider and by 2. The 333000 settings are those of the
  RG353V's own firmware. The 426000 settings are those the Flip's boot
  loader leaves in the D-PHY.
- **Reset:** the panel's `reset-gpios` is optional. Without it pieboot
  drives no reset line and waits the same times.
- **Usable nodes:** `pie,bus-flags` is checked but not applied. A panel or
  `pie,panel-*` node is used only when `status` is absent, `"okay"` or
  `"ok"`. With no usable nodes, pieboot skips bring-up and leaves the
  hardware as found. A panel the boot loader left running stays as it was.
- **Mode:** the panel's mode nearest 60 Hz.
- **Path:** VPLL makes the pixel clock. The VOP2's video port 1 scans out
  one window, Smart0. The DesignWare MIPI DSI host and the MIPI D-PHY send
  the picture in video mode. Only DSI0 at `0xfe060000` and D-PHY0 at
  `0xfe850000` are supported. A PWM drives the backlight.
- **Framebuffer:** as for HDMI. The buffer must leave RAM below it in the
  last range.
- **Scanout:** with a framebuffer, video port 1 must advance before the
  backlight comes on. pieboot samples its line counter for up to three
  frame times.
- **With HDMI:** the panel has the console and HDMI is not touched. HDMI
  takes the console when `pieboot.hdmi=` asks for it or the panel does not
  come up, and a display is connected. It darkens the panel unless `off` is
  in `pieboot.panel` or no usable panel data is present. `dsibars` keeps
  the panel once its bars show.
- **Failure:** when bring-up fails after pieboot powered the panel, it
  turns the backlight off and holds the reset. It turns the supply off if
  it turned it on. When pieboot has started a panel's init list and the
  panel has no reset GPIO, it first puts the DSI host back in command
  mode and sends display off and sleep in. pieboot waits 20 ms before
  them and 120 ms after them. It restores the VOP2 settings, shared
  clocks, routing, resets and power domain.
- **Steps:** with `-v`, as for HDMI.

On an `allwinner,sun50i-h700` board without a firmware framebuffer,
`sundisplay.c` brings up the RG40XX H's parallel RGB panel:

- **Panel data:** `/panel` must have `compatible = "pie,spi9-rgb-panel"`.
  An enabled `pie,panel-*` child gives `pie,modes` as nine cells per mode,
  as for DSI, and `pie,mode-flags` for the sync polarities.
  pieboot selects the 24000 kHz mode nearest 60 Hz. The clock plan makes
  no other pixel clock. Sync widths are at most 1024 pixels or lines, the
  range of the TCON's sync fields.
  `pie,dclk-phase` gives 0, 90, 180 or 270 degrees. The encoding follows
  the panel-facing clock and edge settings. At 180 degrees, bit 26 is
  set and the TCON phase field is zero. `pie,dither = "rgb666"` enables FRM.
  Panel and child status must be absent, `"okay"` or `"ok"`.
- **Serial bus:** `pie,cs-gpios`, `pie,sck-gpios`, `pie,sda-gpios`,
  `reset-gpios` and `enable-gpios` each hold a PIO phandle and three cells
  for bank, pin and flags. The supported wiring is PI8, PI9, PI10, PI14
  and PI15. CS and reset are active low. Each command or parameter gets
  its own nine-clock CS interval. Bit 8 is zero for a command and one for
  a parameter. The byte follows MSB first. Clock idles high.
- **Init list:** `pie,init` is a byte string of
  `CMD COUNT DELAY_MS PARAM...` entries. COUNT is the number of parameter
  bytes. The delay follows the complete entry. Repeated commands stay in
  order. Limits are 64 parameters and 250 ms per entry, 1024 entries,
  65536 bytes and 5000 ms of waits in total.
- **Path:** PLL_DE supplies the DE33 mixer at 600 MHz. PLL_VIDEO0 supplies
  LCD0 at 288 MHz, divided by 12 for an exact 24 MHz pixel clock.
  Both PLLs run in integer mode, with SDM off.
  One XRGB8888 UI layer feeds blender pipe 0 and TCON_LCD0.
  The DE33 clocks and channel routing use its control bank at `+0x8000`.
  UI6 has an identity colour matrix. The output formatter selects RGB
  and eight bits per component before the TCON dithers to RGB666.
  Display block addresses come from the H700 board description.
- **Order:** clocks, mixer and LCD timing first, with output pins
  tristated. Then PD0–PD27 use `lcd0`, serial pins start high, and PI15
  enables the panel. Wait 30 ms. Reset stays high for 15 ms, low for
  50 ms and high for 100 ms. Send the whole init list and wait 50 ms.
  The LCD line counter must advance within three frame times. Then enable
  the output and wait 100 ms. Configure PWM0 from OSC24M at 50 kHz and
  50% active-high duty, then switch PD28 to `pwm0`.
- **Framebuffer:** as for HDMI, below the panic region and below 4 GB.
  Both are placed once BL31, the `/memreserve/` entries and the enabled
  `/reserved-memory` ranges are out of RAM, so they stay clear of those
  and of each other.
  pieboot adds `simple-framebuffer` under `/chosen` for the console and
  `boot_args.Video`. The kernel keeps the allocation out of managed RAM.
- **Mode record:** pieboot adds `/chosen pieboot,display-mode` for the
  kernel. It is 22 little-endian words and a 64-byte panel name, 152
  bytes. The words are the version 1, the size 152, mixer 0, TCON 0 for
  LCD0, UI channel 6 and blender pipe 0. Then come the framebuffer's
  address as low and high words, its length and stride, the format
  `XR24`, the pixel clock in kHz, and the horizontal and vertical cells
  as in `pie,modes`. Then the flags: 1 for hsync high, 2 for vsync high
  and 4 for RGB666 dithering. The last word is the clock phase in
  degrees. The name is the `pie,panel-*` node's, zero-terminated. The
  kernel checks every field against the hardware before it describes
  the boot display. The kernel's `/chosen` gets `pieboot,display` and
  `pieboot,display-mode` only as pieboot set them in this boot. pieboot
  drops any the FDT brought.
- **Failure:** an attempted bring-up leaves PWM0 and the LCD output off.
  PD28 and the PWM bus gate and reset return to their original settings.
  Other changed registers, pin fields, clocks and resets are restored.
  There is no GPIO-high fallback. Shared clock users prevent bring-up.
  So does an IOMMU that is enabled, or out of reset with its bus clock
  off, as the kernel refuses both. `-v` prints each step and its clock and reset state
  before it starts, and every PWM register write.
  `pieboot.panel=off` skips all display access.
  `pieboot.panel=test` shows LCD0's colour check, a red DE background and
  a green framebuffer for 8 s each before the normal output. It renews
  an armed watchdog every second meanwhile.
- **Not done:** adjustable brightness, other DE layers, scaling and HDMI.
  The kernel's backlight and PWM nodes are left intact.

By default the screen is black with a pie in the middle, and pieboot's
messages go only to the UART. The kernel gets `v_display` = 1, graphics
mode, as from `boot.efi`: xnu keeps its text console off the screen, so
the pie stays.

- **`-v`** in the boot-args (the FDT's or the bundle's) turns the screen
  into a text console: pieboot's messages, then the kernel's, since it gets
  `v_display` = 0. With `serial=3`, xnu moves the console to the UART only
  once KDP is set up.
- **No kernel to boot** (no initrd, an initrd that is neither a Mach-O
  kernel nor a bundle, a bundle without the kernel, a broken Mach-O): a
  red question mark flashes over the pie, the ACT LED in step. With `-v`,
  the error is on the screen instead.
- **Any other fatal error** turns the screen to text, with pieboot's
  messages so far (the last 4 KB) and the error.
- **An unexpected exception** at EL2 is printed with its syndrome, return
  address and fault address, and pieboot stops there.
- **A previous boot's panic log** is shown as text for 15 seconds, then
  the pie comes back.

The pie is `pie.png`. `mkpie.py` makes `pie.c` from it and draws the
question mark.

## Bundles

```bash
./mkbundle.py -o xnu.bundle -k kernel.release.bcm2711 -r ramdisk.dmg -a "rd=md0"
```

A bundle (magic `PIEBUNDL`) carries one or more kernels, each with the
board compatibles and CPU features it needs, an optional RAM disk and
optional boot-args. pieboot runs the first kernel that fits the board,
unless the boot-arg `pieboot-kernel=NAME` names one. It takes 16 kernels at
most. The format is documented in `mkbundle.py`.

`-z` makes a version 3 bundle: each kernel compressed with LZ4, to about 43 %
of its size, and a CRC-32 for every part. pieboot 0.1.7 and later read it.

- Such a bundle has a default kernel only if `--default` names one. Without
  it, pieboot stops with a message on a machine that no kernel names.
- pieboot checks its kernel's checksum, also of one that is stored as it is,
  unpacks a compressed kernel to free RAM and copies the segments to their
  place. It turns the MMU and the caches on
  for that, with only this memory mapped. On an EC2 t4g.small it takes 30 ms
  in all, and 7.4 s with the caches off.
- `/chosen` gets `pieboot,unpack`: the microseconds for the checksum, for
  unpacking and for copying, and 1 if the caches were on.

## Boot-args

pieboot reads these from the FDT's `bootargs` and the bundle's:

- `-v`: text on the screen, pieboot's and the kernel's, instead of the pie.
- `pieboot-kernel=NAME`: the bundle's kernel to run.
- `pieboot.caches=0`: unpack a compressed kernel and RAM disk with the caches
  off. It takes many seconds, in which a watchdog that `pieboot.fallback=1`
  armed is not renewed. The MT8189's watchdog is. Read from the FDT's
  `bootargs` only.
- `pieboot.dtb=NAME`: the file in `\dtbs` to use when UEFI firmware does not
  say what machine it is. Read from `cmdline.txt` only.
- `pieboot.addmem=BASE,SIZE`: RAM the firmware does not report.
- `pieboot.memhole=BASE,SIZE`: a range to take out of RAM.
- `pieboot.dmapool=SIZE`: the display pool's size, in bytes or with K, M
  or G, as in `64M`. Use 0 for none. The default is 96 MB on the BCM2711,
  64 MB on the BCM2712 and MT8189, 24 MB on RK3566, H700, H616 and H618
  boards, and none elsewhere. If the value is invalid or overflows, pieboot logs a
  warning and uses the board default.
- `pieboot.fallback=1` or `pieboot.fallback=flag`: a fallback boot, below.
  It is read from the FDT's `bootargs` only.
- `pieboot.hdmi=LIST`: HDMI on RK3566 and RK3568 boards, a comma-separated
  list of `off`; `on`, HDMI ahead of a built-in panel, which every other
  word asks for too; `640x480`, the default, or `1280x720`; `dvi`, the default,
  or `hdmi`, which adds an AVI InfoFrame; `bars`, the VOP2's colour bars
  instead of a framebuffer, to check the link; `probe`, eight test pictures
  of 4 or 8 s each before the console, which tell a missing signal from a
  missing window and show where the window path fails. Each is named on
  the console. Then the hardware is as without them. Read from the FDT's
  `bootargs` and the bundle's, which come last. HDMI stays off with
  `pieboot.addmem` or `pieboot.memhole`.
- `pieboot.panel=LIST`: the DSI panel on RK3566 and RK3568 boards, a
  comma-separated list of `off`; `dsibars`, the DSI host's colour bars
  instead of a framebuffer; or `pattern`, a test image through Smart0.
  The image has red, green, blue and yellow quadrants, a white corner and
  a magenta bottom band. Its framebuffer is kept from the kernel but not
  handed on. Neither console draws on it. `pattern` is ignored with
  `dsibars`, with a message. `off` skips bring-up and leaves the hardware
  as found. A panel the boot loader left running stays as it was. Read
  from the FDT's `bootargs` and the bundle's, which come last. Bring-up is
  also skipped with `pieboot.addmem` or `pieboot.memhole`.
- `pieboot.ramcons=BASE,SIZE`: pieboot's console also goes to a RAM
  console there, in the layout of Linux's ramoops console zone, so that
  the next system can read it after a reset. The range must lie outside
  RAM, including what `pieboot.addmem` adds, and clear of pieboot, the
  FDT and the initrd. SIZE is 13 bytes to 256 MB, and BASE is 4-byte
  aligned. Read from the FDT's `bootargs` only. On H700, H616 and H618
  boards the range must lie inside both a `/memory` range and one
  `/memreserve/` entry instead. The boot loader adds the entry, for example
  with `fdt rsvmem add`. It must stay clear of BL31 at `0x40000000` to
  `0x40040000` and every enabled `/reserved-memory` range. pieboot checks
  these limits before it writes the console header.
- `pieboot.watchdog=1` keeps the MT8189 watchdog running as the kernel
  starts. Otherwise pieboot stops it before entering the kernel.

## MT8189 Chromebook

pieboot 0.1.8 starts the Lenovo Chrome 14M8911 in developer mode.
Use `pie-cros-sign` from mt8189-firmware to pack pieboot, the MT8189
kernel and the device tree into a signed kernel partition. The two slots
are `KERN-A` and `KERN-B`. Include `kern_guid=%U` in the boot arguments
for `pie-cros-slot` to identify the running slot.

The firmware passes the device tree and an initrd that can start between
eight-byte boundaries. pieboot reads the bundle in place. For an unaligned
uncompressed kernel it copies the header and load commands to aligned RAM.

Without a `simple-framebuffer`, pieboot uses the 32-bit framebuffer in
the table at `/firmware/coreboot`. If the address is zero it looks for
an enabled overlay layer with the same width, height and stride.
It restarts the two overlays if the firmware stopped them. It drives
pins 13 and 29 high on `google,obiwan` boards for the backlight.
The kernel gets the framebuffer in `boot_args.Video`.
The table must lie in `/memory`, in a `/memreserve/` entry or in a fixed
`/reserved-memory` range. The framebuffer must lie in `/memory`, clear of
the boot files and the `ramoops` region. pieboot logs a table or a
framebuffer that it refuses. A wrong checksum or entry count of the table
is only logged.

pieboot excludes fixed, enabled `/reserved-memory` ranges and
`/memreserve/` entries outside the boot files. It reserves the framebuffer
for the full mapping the kernel makes in 16 KB pages. It keeps the four
largest remaining RAM ranges when there are more.

Without `pieboot.ramcons`, pieboot uses the console in the firmware's
reserved `ramoops` region if it has no error correction. The kernel keeps
writing there without a serial port. Only on `lenovo,quigon` with an
MT8189 and a coreboot table, `/chosen` can also have `pieboot,last-log`.
It holds up to the last 64 KB left in the RAM console across a reset.
Any user can read it with `ioreg -p IODeviceTree -n chosen`.

pieboot sets the watchdog to 31 seconds. With `pieboot.watchdog=1` it
renews the count before the handoff. The kernel sets its own 15 second
timeout unless `pie_watchdog=0` turns the watchdog off.

pieboot places the kernel in the first RAM range when it fits there. If
not, it tries the other ranges, with a thirty-second of the RAM span free
above it.

## UEFI

UEFI firmware starts `pieboot.bin` as `EFI/BOOT/BOOTAA64.EFI` on a FAT
partition. `blueberry-pie-os-update-boot` keeps that copy. These are the
files that pieboot reads from the partition:

| File | What it is |
|---|---|
| `\xnu.bundle` | the kernels |
| `\xnu.bundle.old` | used when `xnu.bundle` is missing or damaged |
| `\cmdline.txt` | the boot-args, on one line; may be left out |
| `\dtbs\*.dtb` | device trees of boards, 64 at most |
| `\trial\` | a trial start, below |

A message stays up for 15 seconds when pieboot cannot start, and the firmware
goes on. Secure Boot must be off, as the file is not signed.

### The device tree

pieboot takes the first of these:

1. **The file in `\dtbs` that fits the machine best.** Files for all boards
   can lie there together. A file fits if its root has a string list
   `pie,machine-names` with a name of the machine: `VENDOR PRODUCT` as SMBIOS
   has them, or a root compatible or the model of the firmware's own device
   tree. A `*` at the end of a name stands for any rest. A file also fits,
   less well, if its first root compatible is one of the firmware's tree.
   When two files fit equally well, neither is used, with a message.
2. **The firmware's own device tree.**
3. **One made from the ACPI tables,** with the root compatible `pie,sbsa`:
   CPUs, RAM, GICv3 with ITS, PCI hosts, the serial port, timers, the power
   button's pins and a TPM 2.0. `pie,firmware-vendor`, `pie,firmware-product`
   and `pie,firmware-asset` on the root are the names from SMBIOS and the
   board's asset tag. `/chosen pieboot,start-disk` is the disk that the
   bundle came from: the PCI segment, `bus << 16 | device << 8 | function`
   and the NVMe namespace or 0, as three cells. It is there when that disk
   has a PCI function to itself, which a disk on USB, SATA or SCSI has not.
   A machine without a GICv3 is not supported. The facts come from MADT, GTDT,
   FADT, MCFG, IORT and SPCR. The PCI windows stand only in the ACPI bytecode,
   which pieboot does not run, so it asks the firmware's PCI root bridges, which
   list the windows in use. On EC2 the console is a PCI serial port,
   `1d0f:8250`: pieboot finds it on bus 0 and turns its memory decode on, as the
   address in SPCR can be wrong.
4. **The file that `pieboot.dtb=NAME` in `cmdline.txt` names.**

A tree that does not say where RAM is gets it from the firmware's memory map:
the five largest ranges, as the kernel takes no more. The screen that the
firmware set up becomes a `simple-framebuffer`, unless the tree is made from
ACPI tables. RAM ranges below the first one of 256 MB or more are left out.
The random seed comes from the firmware's `EFI_RNG_PROTOCOL`, where it has one.

To add a board, give its device tree the names:

```bash
fdtput -t s board.dtb / pie,machine-names "Maker Board" "Maker Board Pro*"
```

pieboot shows the machine's names when it starts.

### A trial start

A file `\trial\armed` asks for one start with `\trial\xnu.bundle`,
`\trial\cmdline.txt` and `\trial\board.dtb`, each in place of the normal
one if it is there. pieboot deletes `armed` first, so the next start is a
normal one. The kernel must suit the root that it starts, extensions
included. For another kernel, make a root of its own and name that in
`\trial\cmdline.txt`. UEFI's own watchdog ends when pieboot starts, so a trial
that hangs needs a reset from outside. When a file in `\trial` is
damaged, or `armed` cannot be deleted, the normal files start. When pieboot
cannot start a trial for another reason, such as a bundle without a kernel for
the machine, it shows a message for 15 seconds and restarts the machine, which
then starts the normal files. Once UEFI has been left, that needs firmware with
PSCI; without it, the message stays.

## Fallback boot

With the fallback boot, a system that fails to boot falls back to one that
works. The new boot files go in a directory of the boot partition, which
`config.txt` names with `os_prefix`. Their `cmdline.txt` has
`pieboot.fallback=1`. `tryboot.txt` is the old `config.txt`, and its
`cmdline.txt` must not have `pieboot.fallback`.

Before anything else, pieboot sets the firmware's tryboot flag. Then it
arms the PM watchdog with its full count, about 16 seconds. It sets the
count again while it prints a previous panic's log and as it enters the
kernel. It skips the pause after that log. A kernel that boots takes the
watchdog over. With firmware that keeps the flag over a watchdog reset, a
hang, a panic or any later reset then boots `tryboot.txt`'s system once.
That boot clears the flag, so its next reset tries the files on trial
again. A healthy trial's own reboot also ends in `tryboot.txt`'s system.

### Limitations

It does not cover:

- a hang before the flag is set;
- a kernel that runs but never reaches a working user space, since the
  kernel keeps setting the watchdog;
- files missing from the `os_prefix` directory, which the firmware may
  replace with the ones at the top of the partition;
- an `autoboot.txt` with `tryboot_a_b=1`, which changes what the flag
  means.

On a board without the firmware mailbox but with a DesignWare watchdog
(`snps,dw-wdt`), such as the RK3566's, `pieboot.fallback=1` arms that
watchdog with its longest period, 89 seconds at 24 MHz, in its mode that
resets at the end of the count, and sets no flag: the boot loader keeps
its own. It arms a watchdog only when the kernel certainly takes it
over: the device tree has exactly one node that any of the kernel's
watchdog drivers could match, by `compatible`, name, `device_type` or
`model`, and that node is an enabled `snps,dw-wdt` directly below the
root, with at least 0x18 bytes of registers. Enabled means a `status`
that is absent, `okay` or `ok`. Otherwise nothing is armed, and pieboot
says so. A watchdog that does not turn on is reported, and so is one that
is on but does not count in that mode, since it cannot be turned off
again. Once armed, it cannot be disarmed.

On H700, H616 and H618 boards, `pieboot.fallback=1` arms the
`allwinner,sun50i-h616-wdt` watchdog at `0x030090a0` for 16 seconds, its
longest period, in whole-system reset mode, and sets no flag. It arms it
only when that node is the device tree's only watchdog, enabled, and
directly below the root or a `simple-bus` there, and it checks the
registers after. `pieboot.fallback=flag` is refused there.
The pause after a previous panic log is skipped while this watchdog is
armed. Large copies, clears and cache maintenance renew it every 64 KB
on the way to the kernel. The final renewal gives the kernel a full period.

`pieboot.fallback=flag` sets the flag and arms nothing. Use it first on a
board whose firmware has not been tried: if the flag is ignored, the trial
just boots again. If the firmware does not take the flag, pieboot arms
nothing. A mailbox that does not answer in a second is not used again in
that boot. QEMU's `raspi4b` resets at once when the watchdog is armed, so
there the watchdog is left alone. On a Raspberry Pi, the kernel's
`pie_watchdog=0` disarms the watchdog that pieboot armed; a DesignWare
watchdog stays armed. The console says what was done.

## Running and debugging

QEMU boots pieboot with `-kernel`, the bundle as the initrd. On `virt`,
with a GICv2 and EL2:

```bash
qemu-system-aarch64 -M virt,virtualization=on,gic-version=2 -cpu cortex-a72 -m 2G -nographic -kernel pieboot.bin -initrd xnu.bundle -append "debug=0x8 serial=3"
```

`gic-version=3` with `-cpu cortex-a55` boots the RK3566's kernel
(`pieboot-kernel=rk3566`). `-M raspi4b` works too, with `pieboot.addmem`
for the RAM its FDT leaves out. The boot-args here are only examples. An
AArch64 UEFI build of the firmware starts `pieboot.bin` with
`-M virt,gic-version=3,its=on`.

On hardware, pieboot prints on the UART and, with `-v`, on HDMI; the ACT
LED signals where it got to.

## License

pieboot is under the BSD 2-Clause license (see `LICENSE`). The console
font in `font.c` is Spleen 8x16 by Frederic Cambus, also BSD 2-Clause. Its
copyright notice is kept in that file. `dwhdmi.c` comes from NetBSD's
DesignWare HDMI driver by Oleksandr Tymoshenko and Jared D. McNeill, also
BSD 2-Clause, and keeps their notices.
