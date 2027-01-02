# Hackbook Radeon: a fork with a working RX 6400

A macOS graphics driver for the AMD Radeon RX 6000 cards that Apple left out. This fork of [aalmamunsikder/hackbook-radeon](https://github.com/aalmamunsikder/hackbook-radeon) gets a real **Radeon RX 6400** to a picture with Metal acceleration.

> **Experimental.** Tried on one PC and one card. It changes Apple's drivers in memory. Use it from a USB stick, and keep a way back.

## State

| macOS | State |
|---|---|
| Sequoia, build 24H350 | Works: picture on HDMI, correct colours, Metal acceleration, clean graphics |
| Tahoe, build 25G450 (26.7.5) | Works: picture on HDMI, correct colours, Metal acceleration, clean graphics |

Tested with: RX 6400 (device `743f`, revision `c7`) on HDMI at 1920 x 1080, in an HP desktop with an Intel UHD 630, Lilu 1.7.2.

The other cards that the original project lists are untested here.

### What does not work, or is untested

- One screen only on the card.
- No hardware video encoding or decoding.
- Sleep and wake are untested.
- Unplugging a monitor while running can lock up the PC.
- Tahoe has no built-in analog audio on a PC, with or without this driver.

## What this fork adds

- **The screen comes on.** With no Apple firmware to announce the monitor, the driver hands it to macOS itself (`-radeonconnect`).
- **Correct colours** on Navi 24, whose colour conversion registers sit elsewhere.
- **No garbled icons or ghost boxes.** Apple's Metal driver keeps only part of each texture's `pipeBankXor` on a chip with four pipes, so the processor and the card disagreed about where pixels are. The driver now has every texture use zero. This part matches exact bytes, so a macOS update can stop it applying; the glitches then return.

## Use it

1. Build it: fork this repository and run the **Build** action, or take the `driver` file from a finished run under [Actions](../../actions).
2. Put `HackbookRadeon.kext` in `EFI/OC/Kexts` on a USB copy of your OpenCore files, and add it to `Kernel > Add` after [Lilu](https://github.com/acidanthera/Lilu/releases). `MinKernel` `24.0.0`, `MaxKernel` `25.99.99`.
3. Remove any `disable-gpu` or false `device-id` for the card.
4. Add the boot arguments `-radeonconnect gfxrst=4`. On Tahoe, starting without `gfxrst=4` ended in a kernel panic on the test PC. The tested setup also has WhateverGreen, and `-igfxvesa` for the unused Intel graphics.

| Boot argument | What it does |
|---|---|
| `-radeonconnect` | Needed for a picture |
| `radeonwait=15` | Waits longer before announcing the monitor (default 5 seconds). Try it if the screen stays black |
| `-radeondbg` | Slower start, writes `/var/log/HackbookRadeon.txt` |
| `-radeonnoxor` | Turns off the fix for garbled graphics |
| `-radeonoff` | Starts without the driver |

If you report a problem, attach that log. Never upload your `config.plist` without removing the serial numbers.

## How it works

`kext/driver.cpp` is a plug-in for [Lilu](https://github.com/acidanthera/Lilu). It reads the card's number from the card itself and gives the card to Apple's classes for Navi 21 or Navi 23. Then it changes Apple's drivers in memory:

- `AMDRadeonX6000HWLibs`: rows for the card, start values of the chip, and AMD's firmware for shaders, power and the security processor. For Navi 24 also the longer table of power settings.
- `AMDRadeonX6000`: only for Navi 24, one copy engine and no video.
- `AMDRadeonX6000Framebuffer`: the real chip number. For Navi 24 also two screens, and no switching off of parts of the display.
- `AppleGraphicsDevicePolicy`: the board check.

Each place is compared with what is expected first. If one is different, nothing at all is written in that driver.

Boot arguments: `-radeonoff`, `-radeondbg`, `-radeonbeta`, `-radeonconnect`, `radeonwait=N`, `-radeonnoxor`. `radeontrial=0x743f` makes the changes for that card number without a card. What the driver did: `ioreg -r -c HackbookRadeon`. With `-radeondbg` it also keeps a text file, `/var/log/HackbookRadeon.txt`, because macOS can't show the saved messages of a driver that OpenCore adds.

For the RX 7000, macOS lacks the display, power and Metal parts, so that is a driver of its own: `core/` is the part without anything of macOS in it ([how it starts the card and makes a picture](core/README.md)), `mac/` the driver around it, and `bench/` a made-up RX 7600 that QEMU gives to a virtual PC (`vfio-user-pci`). AMD's own Linux driver starts that made-up card as well, and ours is compared with it. Without a boot argument the driver only reads what chip it is. `hbr7000=1` starts the card, `=2` also takes over the picture, `=3` also sets sizes and lights more screens. It needs Lilu, because Apple's screen part is loaded after it ([mac/later.cpp](mac/later.cpp)). `bench forward` is a second made-up card: it stands behind Apple's own forwarding Metal part and writes down what macOS would have a card do.

`shader/` turns Apple's compiled Metal shaders into code for the RX 7000, with LLVM. It also runs that code on the PC, step by step, and compares every number with the same shader on the PC's own processor: `cargo run --release -- compare <file.bc>...`. Apple's shaders aren't here; the tests use small ones of our own.

`metal/` turns what Metal asks for into orders for the card, and it has a made-up card that really carries them out, pixel by pixel. `metal forward <socket> <folder>` does that for a virtual Mac, and AMD's own OpenGL driver in Linux draws on the same made-up card, to check it. WebGL, many games and compressed pictures don't work yet.

## Build it

On Linux. Every tool is fetched into `target/tools` and checked; nothing is installed.

```
kext/get.sh
kext/build.sh target/tools/firmware
kext/zip.py
```

GitHub Actions does the same on every push, so the driver of a release can be compared with the source. `tester/` makes a package that prepares a test stick inside macOS; it's under "Artifacts" of each run.

The check against Apple's code needs the file `SystemKernelExtensions.kc` of your own macOS. It's Apple's and isn't here:

```
kext/test/run.sh <SystemKernelExtensions.kc>
kext/test/installer.sh <BaseSystemKernelExtensions.kc>   # of an installer
RADEON_KC=<SystemKernelExtensions.kc> cargo test --release
```

## Where it comes from

Written from AMD's Linux driver (MIT), AMD's published firmware (unchanged, with its licence), and what Apple's own drivers do. No code of other Radeon drivers for macOS is in it. The work of this fork was done with the help of Claude, an AI model by Anthropic. Please don't send any here: some of them have licences that don't allow it.

Licence: BSD 3-Clause. Part of [Hackbook](https://github.com/aalmamunsikder/hackbook). Not made by or connected to Apple or AMD.
