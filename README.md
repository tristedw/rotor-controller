# rotor-controller

My own controller for the Yaesu G-450ADC at my remote station. An Arduino Uno
drives the rotor's control box through two relays and reads the position pot.
A small PowerShell server on the station PC gives it a web panel and talks to
N1MM Logger+ directly, so N1MM Rotor isn't needed.

Built because the stock setup was always a few degrees off and the old sketch
had its calibration hard coded. This one calibrates itself.

## What's in here

| Path | What it is |
| --- | --- |
| `firmware/rotor/rotor.ino` | Uno firmware: motion, safety, calibration, settings in EEPROM |
| `server/rotor-server.ps1` | Station server: web panel on port 8450, N1MM UDP link |
| `server/rotor-panel.html` | The control panel |
| `server/update-panel.bat` | Pulls the latest panel from GitHub onto the station PC. Adds a desktop icon on first run and keeps itself current |
| `server/cty.json` | Callsign prefix table for the map, built from AD1C's cty.dat |
| `tools/make-cty.py` | Rebuilds `cty.json` from a fresh cty.dat |

## Wiring

| Uno pin | Goes to |
| --- | --- |
| D6 | CW relay (HIGH = turn) |
| D7 | CCW relay (HIGH = turn) |
| A0 | Position pot wiper from the control box |
| D8 | Fault LED |

## How it gets the heading right

**Reading the pot.** Each reading is 16 ADC samples with the highest and
lowest thrown out, then a rolling average over the last 16 readings (20 ms
apart). Relay and motor spikes can't drag it around.

**Motor load.** The pot reads about 7 counts high while the motor is pulling
current. That's taken back off whenever a relay is closed, otherwise every
turn stops early.

**A pot that isn't straight.** The G-450ADC pot isn't linear, so two end
points read wrong in the middle. Auto calibration uses the motor instead: it
turns at a steady speed, so time is a better ruler than the pot. It sweeps
stop to stop CW and then CCW, logs the pot every 0.6 s, and turns time into
degrees. Averaging the two directions cancels the start and stop lag. That
gives a point every 45 degrees and the heading is interpolated between them.

**Known headings win.** If you know where the antenna really points, tell it
(`H` or the Learn box in the panel). That point overrides the sweep points
near it and survives the next auto calibration.

**Stopping on target.** After every turn it waits for the rotor to settle,
checks how far off it ended up, and nudges the stop lead for that direction by
half the error. CW and CCW coast differently, so they're tuned separately.

## Map

The panel has a great circle map centred on the station (azimuthal
equidistant), so a straight line out from the middle is the real beam path and
the distance rings are true. Click anywhere and the rotor turns there. Shift
click takes the long path. The point box takes a callsign, grid square or place
name. US calls use the licence address grid from callook.info, Canadian calls
use the province from the call area, and everything else uses the cty.dat
prefix. It also shows the beam width and live heading, and shades the night
side for grey line.

The station location is set in the Settings tab by address, by the PC's own
location, or by grid. The first time the panel opens it takes a rough fix from
the internet connection so the map isn't centred somewhere random. Location
and beam width are saved with the presets in `rotor-prefs.json`.
The map pulls d3 and the coastlines from jsdelivr, the prefix table from GitHub,
and addresses from OpenStreetMap, so it needs internet on the station PC.
Everything else works without it.

## Auto calibration

About five minutes, all from the panel or `CAL`:

1. Run CCW to the stop and read it
2. Sweep CW to the other stop, logging the pot against time
3. Sweep back CCW, logging again
4. Coast test turning CW, then CCW. The reading right before and right after
   each relay opens gives the motor offset and how far it coasts each way
5. Build the points and save everything to EEPROM

## Firmware commands

USB at 115200. GS-232 style commands still work from any terminal.

| Command | Does |
| --- | --- |
| `C` / `C2` | Heading, GS-232 style |
| `Mhhh` | Turn to compass heading |
| `Gnnn` | Turn to nnn degrees of travel from the CCW stop |
| `R` / `L` | Run CW / CCW until `S` or the soft limit |
| `S` or `A` | Stop |
| `?` / `?S` | Status / settings as one JSON line |
| `CAL` | Auto calibration |
| `Hhhh` | The antenna really points at hhh, learn this spot |
| `Paaaa,nnn` / `PDn` / `PC` | Add, delete, clear calibration points |
| `X key value` | Change a setting |
| `DEF` | Factory defaults |

Settings for `X`: `RANGE`, `START`, `LEADCW` and `LEADCCW` (tenths of a
degree), `RUNOFF`, `STALL` (ms), `MAXRUN` (s), `DIRDLY` (ms), `MARGIN`, `DB`
(tenths), `OVL`, `AVG`, `FILT`, `TUNE`.

## Safety

- No movement for 3 s while running stops the motor and lights the fault LED
- Longest single run 120 s
- Rests 1.5 s before reversing
- Soft limit 1 degree inside each stop
- Watchdog resets a hung board

## Station server

```
powershell -ExecutionPolicy Bypass -File C:\cw\rotor\rotor-server.ps1
```

`rotor-server.vbs` in the Startup folder runs it hidden at login. It:

- owns COM9 and polls the controller 5 times a second
- serves the panel at `http://localhost:8450`
- listens on UDP 12040 for N1MM's `<goazi>` and `<stop>` packets, the same
  ones N1MM Rotor takes, and broadcasts `rotor @ heading*10` on UDP 13010
- keeps panel presets in `rotor-prefs.json` and a log in `rotor-server.log`

Don't run N1MM Rotor at the same time, both want COM9 and UDP 12040.

## Flashing

```
arduino-cli compile -b arduino:avr:uno firmware/rotor --output-dir build
avrdude -c arduino -p m328p -P COM9 -b 115200 -U flash:w:build/rotor.ino.hex:i
```

Stop the server first so COM9 is free. Settings and points live in EEPROM and
survive a reflash.

## Related

[remote-cw-keyer](https://github.com/tristedw/remote-cw-keyer) - paddle keyer
for the same station.

Made by VE7TXK
