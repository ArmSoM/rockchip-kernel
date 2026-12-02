ArmSoM CM5 carrier overlays
==========================

Hardware reference: CM5 schematic V1.3 and CM5-IO schematic V1.1.
CN1 and CN2 each have 100 contacts. CN2-1 through CN2-100 correspond to
module pins 101 through 200. J4 is the official carrier's 40-pin header.
CN3 on that carrier is the analog headphone connector for the ES8388.

Official CM5-IO
--------------

Use rk3576-armsom-cm5-io.dtb and uEnvarmsom-cm5-io.txt. The menu groups
J4, display, cameras and the two module connectors. All options start disabled.
J4 Help lists the header and CN1 pin numbers together. For four-wire UART3-M0,
the CM5 drives TX on J4-23 and RTSn on J4-24. It receives RX on J4-19
and CTSn on J4-21.

The J12 and J25 CSI lanes and the J23 DSI lanes pass through CN2. J25
enable uses CN2-43. J25 I2C4 is shared with J4, and uses address 0x10 for
Raspberry Pi Camera V2 or 0x1a for ArmSoM Camera Module 2. J12 uses I2C5
and can host the OV13850 alongside either J25 module.

The CN2 PWM1 channel 5 option reuses PCIe WAKE# on CN2-11 and disables
PCIe0. On the official carrier, boot from another medium, remove the SSD
and use J15 pin 54 on a passive M-key breakout. Use a separately powered
3.3 V-compatible input with common ground and leave J15 power disconnected.
The PWM controller requires a consumer or userspace configuration to start
a waveform.

The menu rejects mutually exclusive selections; it does not detect connected
hardware. Manual uEnv edits bypass that check. Do not enable alternative muxes
for one controller simultaneously, even when their GPIOs differ.

Custom carrier
--------------

rk3576-armsom-cm5-custom-io.dts is an opt-in starting point. It inherits the
CM5-IO supply topology and retains module networking, storage and HDMI. It
disables the official audio codec/card, fan, LED, Type-C/DP, USB host power and
PCIe consumers before exposing UART7, I2C8, UART8 and audio-pin PWM alternatives.
It is NOT a complete description of an arbitrary customer PCB.

CN1-44/46 can provide bare I2C0 with the base template's codec and Type-C
controller disabled. SPI3 can use two native chip selects on CN1-31 and
CN1-91. The official carrier uses CN1-91 for a camera clock divider and
leaves R7041 open at J25 pin 12. The custom menu also contains the
alternatives for CN1-37/39, CN1-55 and CN1-91. On CM5-IO these nets
control the LCD supplies/reset, switch J12's 5 V rail or load the camera
clock, even with the accessories disconnected.

Review supplies, SD-card wiring, boot medium, clocks and all external devices
against the customer's schematic. Add a carrier-specific compatible, DTS and
uEnv when shipping a product. Never choose this template merely to unlock
extra pins on the official CM5-IO PCB.

For development, use the existing CM5 kernel-6.1 configuration, select the
custom DTS as RK_KERNEL_DTS in the SDK kernel configuration and rebuild the
kernel. Update the kernel/DTB through the normal SDK boot-image or kernel-package
flow; verify that the active DTB is the custom DTB and that /boot/uEnv/uEnv.txt
resolves to uEnvarmsom-cm5-custom-io.txt. Changing only the uEnv symlink does NOT
change the base DTB. The menu rejects custom-only overlays on the official DTB.
The Debian 12 / Ubuntu 22.04 first-boot scripts include a generic fallback:
an otherwise unknown ArmSoM board is accepted only if its matching DTB and uEnv
files exist. Existing board mappings take precedence. A fresh custom-carrier
image needs this first-boot update; an official CM5-IO image does not need a
filesystem rebuild for these device tree and uEnv changes. Future carriers
following this naming convention need no per-board first-boot edits.
No extra filesystem-side JSON or per-carrier Python code is required.

Electrical limitations
----------------------

Camera I2C and some control pins pass through the module's level translator;
validate baud rates and edge quality on the actual PCB. CAN requires an external
transceiver and appropriate termination. I2C needs suitable pull-ups. DSI/CSI,
HDMI and USB differential pairs are not ordinary GPIO expansion pins. SPI0 M0
is not offered because its MISO signal is not exposed by this module revision.
UART4, I2C2 and other module-internal resources remain reserved for their fixed
devices. SD/ADC/debug signals are not repurposed by this change.

Validation scope
----------------

DTB/DTBO compilation and static overlay-merge/conflict checks do not prove
external signal quality. Newly added muxes require electrical and peripheral
tests on the intended carrier before being advertised as hardware-validated.
