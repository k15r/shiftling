# Shiftling

Zwift-style virtual shifting for any training app that can drive an FTMS smart
trainer. A small ESP32-S3 board sits between the bike and the app:

```
Zwift Ride --BLE--> Shiftling <--BLE--> KICKR CORE 2
                        |
                        +--BLE (FTMS trainer "Shiftling")---> training app
                        +--Wi-Fi (OpenBikeControl)----------> buttons in the app
                        +--Wi-Fi (web pages)----------------> phone on the handlebar
```

The app sends the road grade, the rider picks the gear, and the trainer applies
both with its own virtual shifting. The app knows nothing about gears, so switch
its virtual shifting off.

Ridden so far with a KICKR CORE 2, a Zwift Ride and MyWhoosh 5.7.0. ERG mode is
not supported.

## First start

1. Flash the board (below) and power it. Without a known network it opens its
   own Wi-Fi, `Shiftling-Setup`, password `shiftling`. Holding the BOOT button
   for 3 s opens it too.
2. Join it with a phone and choose the home network (2.4 GHz) on the page that
   opens, or at `http://192.168.4.1/wifi`.
3. Open `http://shiftling.local` for the display and the settings.
4. In the training app, choose "Shiftling" as the trainer and connect
   OpenBikeControl for the buttons.

LED: red = nothing found, blue = trainer only, purple = Ride only, green = both,
turquoise = app connected too, blinking = no Wi-Fi, blinking yellow = setup
network open.

## Development

Hardware: ESP32-S3 N16R8. Nothing needs to be configured before building.

```
pio run -e proxy -t upload                                    # over USB
python tools/remote.py HOST update .pio/build/proxy/firmware.bin   # over Wi-Fi
python tools/remote.py HOST log SECONDS FILE                  # read the log
node tools/mock_server.js                                     # web pages without a bike
```

An update restarts the board and clears the recorded ride and the log.
`remote.py` gets its key from the board the first time and keeps it in `keys.json`
(not in git). For another computer, hold the BOOT button for 3 s first.

## Before giving it to anyone else

- A board that was in use holds its owner's Wi-Fi password in flash. Erase it
  first: `pio run -e proxy -t erase`, then flash it again.
- Trainer choice in the settings. Only names containing "KICKR" are accepted
  now, and the trainer must speak the Zwift protocol. Others would need gears
  turned into grade over FTMS.
- ERG mode, for workouts.
- One Wi-Fi update out of eleven ended in an interrupt watchdog restart, cause
  unknown. The last crash is now logged after a restart.
- Read up on patents on virtual shifting (a web search turned up US 11,986,700)
  and check the name properly before selling anything.

## Protocol sources

The Zwift protocol is unofficial. Facts come from
[makinolo.com](https://www.makinolo.com/blog/2024/10/20/zwift-trainer-protocol/)
and our own tests. Buttons follow the
[OpenBikeControl](https://github.com/OpenBikeControl/openbikecontrol-protocol)
specification (MIT).
