# dacvol — PS5 USB DAC volume fix (iFi GO link Max)

## Problem
On PS5 the iFi GO link Max is far too quiet. Findings (2026-11-13):

* PS5 enumerates the DAC in its UAC1 mode (reported as `0000:6011`, class 0xef, bcdDevice 1.01).
* PS5 writes the DAC's Feature Unit (id 3) **master** volume to about **-28.14 dB** (0xe3dc) and leaves ch1/ch2 at 0 dB.
* The DAC only **re-latches its gain when master mute toggles**. Volume writes mid-stream do nothing until then
  (verified: -40 dB inaudible until a mute on/off, then nearly silent; 0 dB + toggle = loud).
* The DAC does not remember volume across power cycles (boots at 44/127 = -41.5 dB in UAC2 mode on Linux).
* Firmware v1.37 (bcdDevice 2.01 in UAC2 mode) is already the latest; it does not change this.

## Build and deploy
```sh
# toolchain: https://github.com/ps5-payload-dev/sdk (v0.45 used); unzip and point PS5_PAYLOAD_SDK at it
export PS5_PAYLOAD_SDK=~/.local/share/ps5-payload-sdk
make                       # -> dacvol.elf
make deploy PS5_HOST=<ip>  # dev copy to /data/dacvol over FTP (port 2121)
make run ARGS="-r"         # run once through elfldr (port 9021) and print the DAC's current levels
make log                   # tail the resident daemon's log
make release               # bump VERSION in the Makefile and push first; publishes a GitHub release
```

## Install with Payload Manager
In pldmgr, add this repository as a source, then install dacvol from it (and add it to autoload):
```
https://github.com/tangestani/dacvol/releases/latest/download/payloads.json
```
pldmgr then shows dacvol's version and offers updates when a newer release is published.
The process appears as `dacvol.elf` in pldmgr's active processes.

## Fix
`dacvol.elf` (ps5-payload-sdk) opens the DAC through `libSceUsbd.sprx`, sets the Feature Unit volume and toggles mute to latch it.
Resident mode (no args) polls master volume every 400 ms; whenever the console rewrites it, dacvol rewrites it as
`value + offset` clamped to `ceiling` (defaults offset 100 / ceiling 0 dB, i.e. always pin the DAC at 0 dB) and toggles mute.
The PS5 only writes the hardware volume once at attach; its slider is applied digitally afterwards, so pinning is correct.
`-k` stops a running instance (matched by process name); `-k` with no other args just stops it.
Log: `/data/dacvol/dacvol.log`. Single instance via `/data/dacvol/lock`.

Options: `-1` one-shot set, `-r` read-only, `-t` mute toggle after set, `-d dB` ceiling, `-o dB` offset,
`-c ch` single channel, `-m 0|1` set mute, `-i vid:pid` extra id, `-v` verbose.

## License
GPL-3.0, like the ps5-payload-sdk it is built with.
