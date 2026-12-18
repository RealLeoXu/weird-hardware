# Pluck Looper

An 8-pad looper box that plays plucks in Ableton. The board doesn't make sound itself: it sends pad hits, two knobs and tilt over USB as MIDI, and a Max for Live device turns them into notes and CCs. Record a phrase, it loops, tilt the box to move any parameter you map.

Demo video: https://youtu.be/JUnJZA06SJk  (a breakcore track: drums on Maschine pads, Pluck Looper on the plucks)

## Hardware

- ESP32 (WROOM)
- 8 pad buttons: GPIO 23 22 21 19 18 5 17 16, record button: GPIO 32 (all to GND（−）)
- 2x EC11 encoders: 33/14 and 34/35
- SSD1306 OLED + MMA8451 accelerometer, shared I2C (SDA 4, SCL 15)

## How it works

- Pads send note-on, the looper on the board records the timing and replays it, so loop hits come out as MIDI too
- Knobs send relative CC, tilt sends X/Y/Z as 0..127
- Record button: press = record, press again = loop, hold 1 s = clear
- The OLED shows loop position and pads; after 5 s idle it turns into an XY scope

## Files

- `firmware/pluck_looper/pluck_looper.ino` – board code
- `m4l/Pluck Looper.amxd` – MIDI effect: pick the serial port, set the 8 notes, set a CC for each knob/tilt axis or Map it to any Live parameter

## Setup

1. Arduino IDE: board "ESP32 Dev Module". Libraries: U8g2, Adafruit MMA8451, Adafruit Unified Sensor
2. Upload (set the device's port menu to "none" first so it lets go of the port)
3. Drop `Pluck Looper.amxd` on a MIDI track before an instrument and pick the usbserial port

Part of [weird-hardware](../).
