# StrainTech

A wearable muscle-strain early-warning device built on an ESP32. It reads motion from an MPU6050 accelerometer, counts steps, jumps and impacts, scores strain risk (green / amber / red), and sounds a buzzer alarm when the athlete reaches the jump limit. Sessions are saved on the device and can optionally be streamed live over MQTT.

> **Not a medical device.** StrainTech gives an early warning based on movement patterns. It does not diagnose injuries. If something hurts, stop and seek advice from a qualified professional.

---

## Features

- One-button menu on a 240x320 colour display (works fully standalone)
- Live session screen: timer, steps, cadence, jumps, best jump height, impacts, risk badge
- On-device graphs of cadence and impact load
- Strain risk screen with the reason for the current risk level
- **Strain alarm:** rapid buzzer beeping on the 3rd jump
- Saves the last 10 sessions to flash, with a detail view and traces
- Optional live streaming over WiFi + MQTT
- Settings for sound, online mode and clearing history

---

## Hardware

| Part | Notes |
|---|---|
| ESP32 Dev Module | Any standard ESP32 dev board |
| MPU6050 | 6-axis motion sensor (I2C), clones supported |
| ST7789 display | 240x320 SPI TFT |
| Push button | Momentary |
| Active buzzer | Beeps when powered (not a passive buzzer) |
| LED + 220 ohm resistor | Optional recording indicator |

### Wiring

| Part | Pin | ESP32 |
|---|---|---|
| MPU6050 | VCC / GND | 3V3 / GND |
| | SDA | GPIO21 |
| | SCL | GPIO22 |
| ST7789 | VCC / GND | 3V3 / GND |
| | SCL | GPIO18 |
| | SDA | GPIO23 |
| | CS | GPIO5 |
| | DC | GPIO16 |
| | RST | GPIO17 |
| Button | one side | GPIO27 |
| | other side | GND (internal pull-up used) |
| Buzzer | (+) | GPIO25 |
| | (-) | GND |
| LED (optional) | GPIO26 -> 220 ohm -> long leg; short leg -> GND | |

---

## Software setup

1. Install the **Arduino IDE** and add ESP32 board support.
2. Install these libraries from Library Manager:
   - Adafruit GFX Library
   - Adafruit ST7789 Library
   - PubSubClient
3. Select the board **ESP32 Dev Module**.
4. Open `StrainTech_v6.ino` and edit the CONFIG section (see below).
5. Upload.

### Configuration

At the top of the sketch:

| Setting | Default | Meaning |
|---|---|---|
| `WIFI_SSID` / `WIFI_PASS` | | Your WiFi network |
| `MQTT_HOST` | `broker.hivemq.com` | MQTT broker |
| `ATHLETE_ID` | `athlete01` | Used in the MQTT topic |
| `JUMP_STRAIN_AT` | `3` | Jumps before the strain alarm |
| `ALARM_MS` | `10000` | Alarm length in milliseconds |
| `CAUTION_SEC` | `0` | Timed caution buzz in seconds (0 = off) |
| `STEP_MIN`, `STEP_OVER_AVG` | `11.0`, `1.0` | Step detection thresholds (m/s^2) |
| `IMPACT` | `30.0` | Impact threshold (m/s^2) |
| `FREEFALL` | `3.0` | Freefall threshold for jump detection (m/s^2) |

> Do not publish your real WiFi name and password if you share or upload this code.

---

## Controls

The device has one button.

| Press | Action |
|---|---|
| **Tap** (under 0.7 s) | Next item / change view |
| **Hold** (0.7 s) | Select / start or stop a session |

### Screens

```
Menu -> Live session -> Graph -> Risk -> Menu
```

| Screen | Tap | Hold |
|---|---|---|
| **Menu** (Live session, History, Settings) | Next item | Open item |
| **Live** | Go to Graph | Start / stop session |
| **Graph** | Go to Risk | Start / stop session |
| **Risk** | Back to Menu | Start / stop session |
| **History** | Next session | Open detail (or go back) |
| **Session detail** | Back | Back |
| **Settings** | Next setting | Change setting |

### Settings

- **Sound:** ON / OFF (turns off all buzzer sounds)
- **Online:** ON / OFF (OFF means no WiFi or MQTT at all)
- **Clear history:** hold once to arm, hold again within 3 seconds to delete
- **Back**

---

## How it works

### Detection

| Event | How it is detected |
|---|---|
| **Step** | Acceleration above `STEP_MIN` and above the running average, at least 280 ms apart |
| **Impact** | Acceleration above `IMPACT`, at least 500 ms apart |
| **Jump** | Freefall (below `FREEFALL`) lasting 0.15 to 1.0 s. Height = g x t^2 / 8 |
| **Cadence** | Steps per minute from the last 8 steps |
| **Stride irregularity** | Standard deviation of step intervals (ms) |

### Risk scoring

Each factor adds points. Total 0 = **green**, 1 to 2 = **amber**, 3 or more = **red**.

| Factor | Amber (+1) | Red-level (+2) |
|---|---|---|
| Jump height drop (after 4 jumps) | over 15% | over 25% |
| Impact load rise (after 20 s) | over 20% | over 40% |
| Stride irregularity | over 60 ms | over 120 ms |
| Load above recent baseline (needs 2+ saved sessions) | +1 | |
| **Jump strain** (reached `JUMP_STRAIN_AT` jumps) | | **+3 (red)** |

### Buzzer behaviour

- The buzzer is **silent during a session** until the strain alarm.
- On the **3rd jump**, the buzzer beeps rapidly for 10 seconds (about 7 beeps a second) and the risk goes **RED** with the reason "Strain: 3 jumps".
- The alarm triggers once per session and stops when the session is stopped.
- Small sounds remain: a button click, a beep when a session starts, and a longer beep when it stops.
- All sounds respect the Sound setting.

### Saved sessions

- The last 10 sessions are stored in flash (Preferences).
- Sessions shorter than 3 seconds are not saved.
- Each session stores duration, steps, jumps, best jump, impacts, average cadence, peak risk, and 40-point cadence and impact traces.

---

## MQTT (optional)

When Online is ON and WiFi connects, the device publishes once per second to:

```
athleteiq/<ATHLETE_ID>/live
```

Example message:

```json
{
  "id": "athlete01",
  "src": "wearable",
  "run": 1,
  "t": 42,
  "steps": 96,
  "cad": 155,
  "jumps": 2,
  "best": 38,
  "imp": 5,
  "risk": 1,
  "riskReason": "Impact rising"
}
```

| Field | Meaning |
|---|---|
| `run` | 1 = session running, 0 = stopped |
| `t` | Session time in seconds |
| `cad` | Cadence (steps per minute) |
| `best` | Best jump height (cm) |
| `imp` | Impact count |
| `risk` | 0 green, 1 amber, 2 red |

> The default broker (`broker.hivemq.com`) is **public**. Anyone who knows the topic can read the data. Use a private broker for real athletes.

---

## Troubleshooting

| Problem | Fix |
|---|---|
| "MPU6050 not found" on screen | Check SDA/SCL wiring (GPIO21/22) and 3V3 power |
| Buzzer silent | Check Settings -> Sound is ON, buzzer polarity (+ to GPIO25), and that it is an **active** buzzer. Test with a simple HIGH/LOW sketch |
| Alarm triggers before 3 real jumps | The sensor counted false jumps from shaking. Raise the minimum airtime in `loop()`, for example `t>0.25` instead of `t>0.15` |
| Jumps not counted | Small hops may be too short. Jump higher, or lower the `0.15` airtime limit |
| Steps over- or under-counted | Adjust `STEP_MIN` and `STEP_OVER_AVG` for where the sensor is worn |
| Won't connect online | Check WiFi name and password. Set Online to OFF to use fully offline |

---

## Limitations

- Thresholds (`STEP_MIN`, `IMPACT`, `FREEFALL`) depend on where the sensor is worn and who wears it. Test and tune them.
- Jump height is estimated from airtime and is approximate.
- The jump-count alarm is a fixed rule, so treat it as a caution signal, not a measure of actual muscle strain.
- Buzzer beeps for start/stop use `delay()` and briefly pause the screen.

---

## Ideas for the future

- Hard landing spike detection (a single landing far above the athlete's average)
- Cadence collapse detection (sudden drop in stride rate)
- Left/right step asymmetry
- Per-athlete calibration at the start of a session
- Gyroscope-based balance and sway detection
- Heart rate sensor for fatigue trends
