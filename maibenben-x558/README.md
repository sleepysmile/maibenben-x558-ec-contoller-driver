# MAIBENBEN X558 unified driver

`maibenben_x558.ko` is an out-of-tree driver for the MAIBENBEN MaiBook X558
(Uniwill/Tongfang EC). It combines the one-zone RGB keyboard, the mode button,
and the safe manual fan `hwmon` interface. It is restricted to DMI vendor
`MAIBENBEN` and board `X558`.

The driver binds the Uniwill event WMI GUID
`ABBC0F72-8EA1-11D1-00A0-C90629100000` to receive the mode-button event, and
uses management GUID `ABBC0F6F-8EA1-11D1-00A0-C90629100000`, method `4`, for
all EC access. A single mutex serializes complete EC transactions across LED,
profile, temperature, and fan operations. Do not load it with `uniwill_laptop`,
which owns the same event WMI device.

## Build

Run the commands below from `maibenben-x558/`. You need `make`, a C compiler,
and the prepared headers for the target kernel with ACPI WMI, hwmon and
multicolor LED class support. `modinfo`, `modprobe` and `depmod` come from
`kmod`.

```bash
make clean && make W=1
modinfo maibenben_x558.ko
```

Install for the currently running kernel after a successful build:

```bash
sudo make install
```

This installs the module under `/lib/modules/$(uname -r)/updates/maibenben-x558/`
and runs `depmod`. It does not configure automatic loading or blacklist
`uniwill_laptop`. To target a different kernel, set
`KDIR=/lib/modules/<release>/build` for both build and install. Installation
uses the release recorded in those headers, not the running kernel's release.

Do not write EC RAM directly from userspace. Loading or hardware testing can
change cooling and power behavior and must be done only with explicit approval.

Before loading the `.ko` directly with `insmod`, load its LED dependency:

```bash
sudo modprobe led-class-multicolor
sudo insmod maibenben_x558.ko
```

`insmod` does not resolve dependencies itself. Alternatively, install the
module under `/lib/modules/$(uname -r)/`, run `depmod`, and use `modprobe`.

## Keyboard and mode button

The standard multicolor LED ABI is available at:

```text
/sys/class/leds/maibenben:multicolor:kbd_backlight/
```

Brightness is `0..4`; RGB intensities are `0..255` and are converted to the EC
range `0..50`. A zero RGB triplet turns the keyboard off instead of writing an
EC zero colour, because this firmware interprets that colour as a reset to its
default colour. The driver explicitly sets brightness to `0` at every module
load, so the keyboard starts with its backlight off.

The LED class turns the backlight off during suspend and reapplies the
requested brightness and color on resume. A requested brightness of `0`
is reapplied without programming the RGB registers.

WMI event `0x0b0` schedules profile handling outside the WMI callback. The
button cycles Office -> Gaming -> Turbo -> Office, preserving non-profile bits
in EC register `0x0751`:

| Profile | Profile bits |
|---|---:|
| Office | `0xa0` |
| Gaming | `0x00` |
| Turbo | `0x10` |

Before this write the driver enables EC profile control using `0x0741 = 1`; it
clears that control on removal if it enabled it. `0x0751.6` (`0x40`) is Fan
Boost in the Windows Gaming path, not a fourth profile.

Read the active raw profile without writing EC RAM (the WMI device directory
may include a numeric suffix on newer kernels):

```bash
cat /sys/bus/wmi/devices/ABBC0F72-8EA1-11D1-00A0-C90629100000/performance_mode_raw
```

## Fans

The driver checks `0x078e.6` before registering two temperature inputs, two
read-only tachometer channels, and two PWM channels through `hwmon`. CPU and
GPU temperatures are read from `0x043e` and `0x044f` and reported in
millidegrees Celsius. `fan1_input` reads Main fan RPM from big-endian EC bytes
`0x0464..0x0465`; `fan2_input` reads Secondary fan RPM from `0x046c..0x046d`.

- `pwm*_enable=1` enters manual mode and initially sets both fans to 50%.
  The mode is shared: writing either `pwm*_enable` affects both fans.
- PWM values must be `64..255` (at least 25%).
- `pwm*_enable=2` restores EC automatic fan control.
- Manual-mode requests and PWM changes return `-EBUSY` when `0x0751.6`
  Fan Boost is active. Fan code reads this register but never writes it.

`manual_transaction_started` is set directly before the first EC write that
changes the fan tables. EC errors while entering manual mode or updating PWM
attempt to clear `0x07c6.2` and `0x07c5.7`. If that rollback fails, PWM changes
are blocked, `pwm*_enable` reads fail with `-EIO`, and the driver logs the
failure. Another automatic request, a later manual request, or driver removal
retries the rollback.

The driver unregisters the `hwmon` interface before restoring automatic
control on removal, preventing a concurrent sysfs write from re-enabling
manual control. These error-path changes reuse the existing EC protocol; they
do not introduce new register addresses or fan table values.

## Windows evidence

The supplied `ControlCenter_5.52.49.6_MBB.zip` was analysed statically only;
none of its Windows executables or drivers were run. `GCUService.exe` calls the
`ACPIDriverDll.dll` `ReadEC`/`WriteEC` interface backed by `UWACPIDriver.sys`.
In `MyFanManager_RamFan1p5_Normal.SetFanMode`, Windows writes `0x0751` as
Gaming `0x00` (or `0x40` with separate Fan Boost), Office `0xa0`, and Turbo
`0x10`. The Windows transaction also changes PL1/PL2/PL4, Tau, fan tables,
AC/DC settings, registry state, and OSD. Those values are model settings, not
a safe fixed sequence, so this driver changes only the confirmed profile bits.
