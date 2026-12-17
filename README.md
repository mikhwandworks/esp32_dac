# ESP32-WROVER + PCM5102A Bluetooth Audio Receiver (Starter Firmware)

A clean, minimal **ESP-IDF v6.1** Bluetooth Classic A2DP receiver firmware built specifically to stream music from your phone to earbuds using **only an ESP32-WROVER and a PCM5102A I2S DAC**—no buttons, no LED matrix, no rotary encoder, no external amp, and no companion app required.

## Features
- **High-Resolution Codecs:** Supports **LDAC** (up to 96 kHz / 24-bit), **aptX-HD**, **aptX**, **aptX-LL**, **AAC**, **Opus**, and **SBC** (via the vendored patched Bluedroid component in `components/bt/`).
- **Earbud-Friendly Output:** Pure stereo output (no split-ear crossover), smooth click-free AVRCP phone volume control, and a perceptual volume curve so low phone volume steps aren't overly loud in sensitive earbuds.
- **Dual-Core Split Pipeline:** Core 1 handles Bluetooth Classic + codec decoding; Core 0 renders Q1.31 audio to 32-bit I2S DMA with APLL clock accuracy.
- **Fits Any ESP32-WROVER:** Uses a clean 4 MB flash partition table (`partitions.csv`) and avoids PSRAM-reserved GPIOs (`GPIO 16`, `GPIO 17`).

---

## 1. Wiring (ESP32-WROVER → PCM5102A)

| ESP32-WROVER Pin | PCM5102A Pin | Notes |
|---|---|---|
| `3V3` | `VIN` / `VCC` | 3.3V power (use `5V` only if your PCM5102A board requires 5V on `VIN`) |
| `GND` | `GND` | Common ground |
| `GPIO 27` | `BCK` | I2S Bit Clock (configurable in `menuconfig`) |
| `GPIO 25` | `LCK` / `LRCK` | I2S Left/Right Word Clock (configurable in `menuconfig`) |
| `GPIO 26` | `DIN` | I2S Audio Data (configurable in `menuconfig`) |
| `GND` | `SCK` | **Required:** PCM5102A generates its own MCLK internally when `SCK` is grounded |

### PCM5102A Breakout Board Solder Pads / Control Pins
Check the back/front of your PCM5102A module (`FLT`, `DEMP`, `XSMT`, `FMT`):
- **`SCK` / `H1L`:** Bridge to `GND` (or wire `SCK` pin to `GND`).
- **`FLT` (Filter), `DEMP` (De-emphasis), `FMT` (I2S Format):** Leave at default (`LOW` / `GND`).
- **`XSMT` (Soft Mute):** Must be `HIGH` (`3.3V`) for sound output. Most breakout boards already pull `XSMT` high via an onboard resistor, or have an `XSMT` pin you can wire to `3V3` if muted.

Plug your earbuds directly into the PCM5102A's **3.5mm jack**.

---

## 2. Building and Flashing (ESP-IDF v6.1)

This project targets **ESP-IDF v6.1** (matching the vendored `components/bt/` codec stack).

### Prerequisites
Install **ESP-IDF v6.1** (for example into `~/esp/esp-idf`):
```bash
mkdir -p ~/esp && cd ~/esp
git clone -b v6.1 --recursive https://github.com/espressif/esp-idf.git
cd esp-idf
./install.sh esp32
```

### Build & Flash
1. Load the ESP-IDF environment in your terminal:
   ```bash
   source ~/esp/esp-idf/export.sh
   ```
2. Navigate to this project folder and select the `esp32` target (only needed once):
   ```bash
   cd /home/mikhwand/.gemini/antigravity/scratch/esp32_dac
   idf.py set-target esp32
   ```
3. *(Optional)* Customize the Bluetooth name, I2S pins, or earbud volume curve:
   ```bash
   idf.py menuconfig
   # Look under: "ESP32-WROVER PCM5102A A2DP Sink"
   ```
4. Build and flash to your ESP32-WROVER (replace `/dev/ttyUSB0` with your serial port):
   ```bash
   idf.py build
   idf.py -p /dev/ttyUSB0 flash monitor
   ```
   *(On some ESP32-WROVER boards, hold the `BOOT` button if `Connecting...` hangs during flashing.)*

---

## 3. Usage
1. Power on the ESP32-WROVER.
2. Open Bluetooth settings on your phone and pair with **`ESP32-WROVER-DAC`**.
3. Play music—check your phone's Bluetooth device settings to enable **LDAC / aptX-HD / AAC** if your phone supports it.
4. Control playback volume directly from your phone's volume buttons.

---

## Credits & Licenses
- High-resolution Bluedroid codec extensions (`components/bt/`) are sourced from [WillyBilly06/ESP32-A2DP-SINK-WITH-CODECS-UPDATED](https://github.com/WillyBilly06/ESP32-A2DP-SINK-WITH-CODECS-UPDATED).
- Codec libraries (`libldac-dec`, `libfreeaptx`, `libaac-lc` / Helix AAC, `opus`, `sbc`) and ESP-IDF components retain their respective upstream licenses.
# esp32_dac
# esp32_dac
