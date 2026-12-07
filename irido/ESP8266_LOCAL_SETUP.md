# ESP8266 local dashboard and power recovery

## Important current status

This branch adds a local-AP firmware starting point and persistent recovery manager.
It does not modify the existing Render deployment or the `main` branch.

The existing React dashboard uses the same three core routes:
- `GET /api/status`
- `GET /api/settings`
- `PUT /api/settings`
- `POST /api/command`

The React dashboard now includes a recovery prompt. It displays
`recoveryRequired` / `previousActivity` and sends one of
`RECOVER_OPEN`, `RECOVER_CLOSE`, or `STOP`. START and DEPEND are disabled while
recovery is pending. The dashboard build and hardware behavior still require testing.

## Wi-Fi

- SSID: `PLACIDE_SMART_CURTAIN`
- Password: `12345678`
- Open: `http://192.168.4.1`

Connect the iPhone to this Wi-Fi network, then open the address in Safari.
This access point is local; it does not provide internet access.

## Hardware mapping

| Function | NodeMCU pin |
|---|---|
| Close group relay CH1 + CH2 | D1 + D2 |
| Open group relay CH3 + CH4 | D0 + D5 |
| AUTO physical button | D7 |
| DEPEND physical button | D6 |
| LDR analog output | A0 |

Relay inputs are active LOW. The sketch writes both groups OFF during boot
before starting the web server. Do not connect the motor supply to the
NodeMCU 3.3 V pin. Use a suitable motor supply, common ground where required,
and a properly rated relay/driver.

## Build and upload

1. Install Arduino IDE and the ESP8266 board package.
2. Select the correct ESP8266 NodeMCU board and its flash size.
3. Install the ESP8266 LittleFS uploader matching your Arduino IDE version.
4. Copy `smart_curtain_local_ap.ino` and `recovery_manager.h` into a sketch
   folder named `smart_curtain_local_ap`.
5. Build the React app from `irido/frontend` with `npm install` then
   `npm run build`.
6. Upload the contents of `irido/frontend/dist` to LittleFS using the uploader.
   Keep the generated `index.html` and `assets/` directory structure.
7. Upload the sketch to the ESP8266.

The repository's React bundle size and the selected ESP8266 flash partition
must be checked before assuming the whole dashboard fits. If LittleFS reports
insufficient space, do not erase firmware or change the partition blindly.
Use a smaller static dashboard build or an ESP32 host instead.

## Automatic and manual operation

- AUTO triggers one close action when brightness crosses to the bright state.
- When brightness is below the threshold continuously for the configured close time, AUTO triggers one open action. It does not repeatedly restart the same action while the sensor remains in the same light state.
- DEPEND alternates between timed CLOSE and timed OPEN. Pressing while moving stops the current action and makes the opposite direction the next step.

## Recovery behavior

- The recovery record is stored in EEPROM bytes 96 onward, separate from the
  first 16 bytes used here for settings. Check the original firmware's EEPROM
  layout before combining these files with it.
- Before a motor starts, the firmware saves MOVING_OPEN or MOVING_CLOSE.
- When the timed movement finishes, it saves the completed direction.
- If power disappears during movement, the next boot changes that record to
  INTERRUPTED and leaves both relay groups OFF.
- The dashboard displays the recovery prompt and asks the user to choose OPEN, CLOSE, or STOP.
- No limit switches are used. The controller cannot know the true physical
  curtain position after an interruption; any time-based position is only an
  estimate.

## Safety / validation still required

This is an integration draft, not a verified final motor controller. No Arduino compilation or React production build has been run in this environment. In
particular, test with the motor disconnected first. Confirm relay polarity,
pin mapping, boot behavior, API JSON, browser asset paths, flash partition,
and duplicate command handling. The current sketch is a basic local API
implementation; automatic sensor behavior and the manual sequence should be
reviewed against the final operating rules before driving the real motor.
