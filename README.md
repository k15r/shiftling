# Shiftling

Zwift-style virtual shifting for any training app that can drive an FTMS smart
trainer. A small ESP32-S3 board sits between the bike and the app:

```
Zwift Ride --BLE--> Shiftling <--BLE--> KICKR CORE 2
                        |
                        +--BLE (FTMS trainer)---------------> training app
                        +--Wi-Fi or BLE (OpenBikeControl)---> buttons in the app
                        +--Wi-Fi (web pages)----------------> phone on the handlebar
```

The app sends the road grade, the rider picks the gear, and the trainer applies
both with its own virtual shifting. The app knows nothing about gears, so switch
its virtual shifting off.

Ridden so far with a KICKR CORE 2, a Zwift Ride and MyWhoosh 5.7.0. ERG mode is
not supported.

## First start

1. Flash the board (below) and power it. Without a known network it opens its
   own Wi-Fi, e.g. `Shiftling-514-Setup`, password `shiftling`. Holding the BOOT
   button for 3 s opens it too.
2. Join it with a phone and choose the home network (2.4 GHz) on the page that
   opens, or at `http://192.168.4.1/wifi`.
3. Open the address shown there, e.g. `http://shiftling-514.local`, for the
   display and the settings.
4. In the training app, choose "Shiftling 514" as the trainer and connect
   OpenBikeControl for the buttons.

The three characters come from the chip's hardware address, so several boards can
share a home. The name can be changed in the settings. Two boards near the same
bike still compete for the trainer and the Ride: power only one.

To forget the Wi-Fi network, name, key, settings and rides, use the button at the end of
the settings page, or hold the BOOT button until the LED turns steady white after
10 s and let go. Holding it for more than 30 s does nothing.

"Training starten" on the display, or a key, begins a recording at zero and "Training
beenden" saves it, whatever its length. Breaks do not split it, but a restart of the
board does. Three short buzzes confirm the start, three long ones the end. Outside a training, rides of 5 minutes or more are saved in flash by themselves, with room for about
75 hours; then the oldest goes. `/rides` lists them and offers each as a FIT file.
Speed, distance and climb are estimates. If the app is set to send only part of
the real grade, enter the same percentage in the settings, or they come out wrong. The date comes from `pool.ntp.org`. Such a
ride ends when a training starts or after a break of 30 minutes.

The controller vibrates once the trainer has taken a new gear, right for harder and
left for easier, and twice on both sides when there is no gear left.

Automatic shifting ("Automatik an/aus") has no key until you choose one on `/keys`.
It takes the cadence at that moment as its target and shifts to stay near it; off and
on again takes a new one. Shifting yourself pauses it for 5 s. One buzz on both sides
means switched on or off, two that you were not pedalling. The display shows the target
with buttons to change it by 2 rpm; keys can do that too.

`/keys` shows the controllers, lights up the key that is pressed and sets what each
does. A key can have a second action for a long press (0.7 s); its first one then
waits for the release. Actions the connected app does not list are marked.

MyWhoosh 5.7.0 steers over Wi-Fi but ignores the choice at junctions. The settings
offer to pose as a CYCPLUS BC2 as well, to be paired there as a steering device, but
that did not help at junctions either. It is off unless switched on, as apps cannot
find the OpenBikeControl buttons over Bluetooth meanwhile.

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

An update restarts the board, which ends the ride and clears the log. Saved rides stay.
`remote.py` gets its key from the board the first time and keeps it in `keys.json`
(not in git). For another computer, hold the BOOT button for 3 s first.

## Before sharing the code

- Trainer choice in the settings. Only names containing "KICKR" are accepted
  now, and the trainer must speak the Zwift protocol. Others would need gears
  turned into grade over FTMS.
- ERG mode, for workouts.
- One Wi-Fi update out of eleven ended in an interrupt watchdog restart, cause
  unknown. The last crash is now logged after a restart.
- Check the name properly.
- A ready-made firmware file would also contain the libraries below, so their
  licence texts have to come with it.

## Protocol sources

The Zwift protocol is unofficial. Facts come from
[makinolo.com](https://www.makinolo.com/blog/2024/10/20/zwift-trainer-protocol/)
and our own tests. The vibration command, the CYCPLUS BC2 messages and hints on how
MyWhoosh behaves come from studying
[BikeControl](https://github.com/jonasbark/swiftcontrol); none of its code or
images are used. Buttons follow the
[OpenBikeControl](https://github.com/OpenBikeControl/openbikecontrol-protocol)
specification (MIT).

## Licence

[Apache License 2.0](LICENSE). Contributions come under the same licence.

The libraries are downloaded when building and keep their own licences:
[NimBLE-Arduino](https://github.com/h2zero/NimBLE-Arduino) (Apache 2.0) and the
[Arduino core for the ESP32](https://github.com/espressif/arduino-esp32) (mostly
LGPL 2.1 or later).

Shiftling is an independent hobby project, not connected with or endorsed by Zwift,
Wahoo, MyWhoosh or CYCPLUS. Their names only say what it works with and belong to
their owners. Virtual shifting may be covered by patents in some countries, for
example US 11,986,700. Check that yourself before any commercial use.
