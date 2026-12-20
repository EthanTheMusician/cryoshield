# CryoShield

Team and product website for CryoShield, our 2026–27 Conrad Challenge (Health Sciences) entry,
plus the firmware for the cooling cap.

**Website:** https://ethanthemusician.github.io/cryoshield/

```
cryoshield/
  docs/                                         the website (GitHub Pages serves this folder)
    index.html, product.html, impact.html, team.html
    styles.css, logo.svg, cutaway.svg
  firmware/cryoshield_lid/cryoshield_lid.ino    ESP32 code for the cap (Arduino IDE)
  app-prototype/                                phone app prototype, on hold (not on the website)
```

## Editing the website

- Each page is a plain HTML file in `docs/`. Open it in any text editor, change the words, save, then
  commit and push. The live site updates about a minute later.
- Text in **yellow** on the site (`<em class="todo">[...]</em>` in the HTML) is something the team still
  needs to fill in: names, photos, test results, statistics with sources. Search the files for
  `class="todo"` to find every one, and delete the `<em class="todo">` wrapper once it's filled in.
- Dashed boxes are photo and video slots. Replace a `<div class="slot ...">...</div>` with an `<img>`
  or your video's embed code.
- Conrad's rules say AI help must be cited. The footer credits the AI used to build the site; mention
  it in your submission too.

## 1. Wiring (ESP32 DevKit)

| Part | ESP32 pin | Notes |
|---|---|---|
| DS18B20 data | GPIO 4 | 4.7 kΩ resistor between data and 3.3 V. Power from 3.3 V + GND |
| Peltier elements (in the cap) | GPIO 26 and 33 | Each pin goes to the gate of a **logic-level** MOSFET (e.g. IRLZ44N) that switches one element. If all elements share one MOSFET, use just GPIO 26 and set `PELTIER_PINS[] = { 26 }`. Never power a Peltier from an ESP32 pin itself |
| Fan switch | GPIO 27 | Another MOSFET for the heat-sink fan. Set `PIN_FAN = -1` if the fan is wired with the Peltiers |
| Active buzzer (optional) | GPIO 25 | Set `PIN_BUZZER = -1` if none |
| OLED SSD1306 128×64 | SDA 21, SCL 22 | I2C address 0x3C |
| INA219 (optional, ~$3) | SDA 21, SCL 22 | Put it in the 5 V line from the power bank. Without it, battery % is a guess |

Pin numbers are at the top of the `.ino` file; change them there if your wiring differs. Also set
`NUM_PELTIERS` and `WATTS_PER_PELTIER` there: without an INA219 they're used to guess battery use.
All the elements switch on and off together.
If you use an Arduino instead of an ESP32: a classic Uno has no Bluetooth, so this won't work on it.

## 2. Put the firmware on the ESP32

1. Arduino IDE → **Boards Manager** → install **esp32 by Espressif**.
2. **Library Manager** → install OneWire, DallasTemperature, Adafruit SSD1306, Adafruit INA219.
3. Open `firmware/cryoshield_lid/cryoshield_lid.ino`, pick your board (e.g. "ESP32 Dev Module") and port, click Upload.
4. Open **Serial Monitor** at 115200. Every 5 s you should see a line like
   `T=5.12 C  cooling=0  bat=87%  0.50 W  phone=0`.

**Check Bluetooth before the app:** install the free **nRF Connect** app on a phone, scan, and you should
see "CryoShield". Connect and you'll see the service ending in `5070` with three characteristics.

## 3. App prototype (on hold, not part of the website)

Web Bluetooth only works on a secure web address (https) or on `localhost`, and not inside another page
(so not inside the claude.ai artifact preview).

- **On this computer:** in this folder run `python -m http.server 8767 --directory app-prototype` and open
  http://localhost:8767 in Chrome or Edge.
- It is no longer published online; the website replaced it.

Then: Live lid → **Connect to lid** → pick "CryoShield". On the Lid tab, turn on phone alerts and
"Keep screen on while monitoring".

**Demo** mode keeps the simulator from the first demo, for judges who don't have the hardware.

## 4. The Bluetooth protocol (both sides must match)

Service `72a73460-37ee-423b-b6fe-5a91ea9f5070`. All numbers are little-endian.

**Status** `…5071`: read + notify every 5 s. 16 bytes:

| Bytes | Meaning |
|---|---|
| 0–1 | Temperature × 100, signed (`-32768` = no reading) |
| 2 | Flags: bit0 cooling on · bit1 went over 25 °C · bit2 sensor error · bits3–4 power source (0 battery, 1 wall, 2 solar, 3 unknown) · bit5 clock set · bit6 battery measured by INA219 · bit7 went below 0 °C |
| 3 | Battery % |
| 4–5 | Power draw in milliwatts |
| 6–9 | Seconds since the lid switched on |
| 10–11 | Highest temperature for this pen × 100 |
| 12–15 | When it first went over 25 °C, unix seconds (0 = never, 1 = time unknown) |

**History** `…5072`: notify, sent after command 02. First packet `FF FF | count (2) | uptime of newest reading (4)`,
then packets of `index (2) | up to 8 temperatures × 100 (2 each)`, oldest first, one reading per 5 minutes.

**Command** `…5073`: the phone writes:

| Bytes | Command |
|---|---|
| `01` + unix time (4) | Set the lid's clock (the app does this on every connect) |
| `02` + count (2) | Send the last *count* history readings |
| `03` | New pen loaded: clear the over-25 °C record, freeze record and highest temperature |
| `04` + source (1) | Set power source (0 battery, 1 wall, 2 solar) |
| `05` | Power bank is fully charged again (battery back to 100%) |
| `06` | Start the 14-day clock now (by hand) |

## 5. Known limits

- The app only gets readings and alerts **while the page is open**. Background alerts need a real
  phone app (next step: wrap this same code with Capacitor).
- The lid can't read the power bank's charge level. Battery % is counted from the power the lid uses
  since you last pressed "Power bank fully charged". With an INA219 that's measured; without it it's a guess.
- The lid's history lives in memory, so it's lost if the lid loses power. The over-25 °C and freeze
  records, highest temperature and battery count are saved in flash and survive.
- There is no wax indicator, so the ESP32 is the only record of heat. If it loses power it can't see
  the temperature. The app then shows an **unmonitored gap** with its length (up to how long the lid
  could have been off), and the Lid tab has **Start 14-day clock now** for when the pen may have got warm.
