# FliX Lite — IPEM Plus Firmware & AC Measurement Guide

Development and bring-up firmware for the **DitroniX IPEM Plus** (`ESP32-C5` / `ATM90E36A` / `LoRa SX1262`), paired with a complete hardware, AC wiring, jumper, and register reference compiled from the `1.2606.104P` schematics and datasheets.

![IPEM Plus Overview](docs/images/IPEM%20Plus%20-%20Overview.png)

## Table of Contents
1. [Firmware Overview (FliX Lite)](#1-firmware-overview-flix-lite)
2. [PlatformIO Setup & Configuration Options](#2-platformio-setup--configuration-options)
3. [Safety & Galvanic Isolation](#3-safety--galvanic-isolation)
4. [Board Terminal Connections](#4-board-terminal-connections)
5. [Powering the IPEM Plus](#5-powering-the-ipem-plus)
6. [AC Voltage Wiring & Jumper Configurations](#6-ac-voltage-wiring--jumper-configurations)
7. [AC Current Sensors (CT Clamps & Rogowski Coils)](#7-ac-current-sensors-ct-clamps--rogowski-coils)
8. [How IPEM Plus Reads & Processes AC](#8-how-ipem-plus-reads--processes-ac)
9. [Production Schematics (1.2606.104P)](#9-production-schematics-12606104p)
10. [Updates, Acknowledgements & Resources](#10-updates-acknowledgements--resources)

---

## 1. Firmware Overview (FliX Lite)

This release of **FliX Lite** (`v260703`) is an Arduino/PlatformIO bring-up and diagnostic firmware for the **IPEM Plus** (`ESP32-C5` + `ATM90E36A`) used as the factory baseline test prior to shipping. It verifies core GPIOs, I2C peripherals, RS485 TX, RGB/OLED indicators, and ATM90E36A metering registers, and can be used as a starting point for custom IoT firmware.

### Firmware Scope

| In Scope (Implemented) | Out of Scope (Not Implemented) |
| :--- | :--- |
| **ATM90E36A SPI Metering Readout:** Hardcoded calibration init, status checks, and live USB Serial readout (`115200` baud) of voltage, current, power, PF, phase angle, THD+N, temperature, and frequency. | **Wireless / IoT Stack:** No Wi-Fi, BLE, Zigbee, MQTT, Web UI, or OTA (`Wi-Fi Options` in `src/main.cpp` is an empty header). |
| **GPIO & LED Verification:** Boot-time WS2812B RGB test and periodic `50 ms` pulsing of `OPTO_OUT`, `GPO_PWM`, `USER_LED`, and `ENLP`. | **LoRa / LoRaWAN (`SX1262`):** Intentionally omitted to protect the RF PA when running without an antenna. |
| **Basic RS485 TX Test:** Sends plain-text `LineVoltage1`, `LineCurrentCT1`, and `"Hello World - Test"` over `Serial1` (`9600` baud). | **RS485 RX / Modbus & Button Handling:** RS485 is TX-only plain text; `User_Button` (`GPIO28`) is configured as input but never polled. |
| **I2C Bus Discovery & Optional OLED:** Scans `0x01–0x7E` to list attached devices and drives an I2C OLED (`0x3C`/`0x3D`) if present. | **Onboard Sensor Drivers, Energy Logging & DMA:** `TMP102`, `DS3231SN` RTC, `EEPROM`, and `ADS1115` are only detected by the I2C scan (not read/written); `GetImportEnergy()` / `GetExportEnergy()` exist in `ATM90E3x.cpp` but are unused; no DMA streaming or individual harmonic DFT bins (`0x100–0x1D1`). |

### Project Structure
* [`src/main.cpp`](src/main.cpp) — `setup()`, `loop()`, and `DisplayRegisters()` formatting/output logic.
* [`include/Hardware.h`](include/Hardware.h) — User configuration switches, ATM90E3x calibration constants, GPIO pin definitions, I2C bus scanner (`ScanI2CBus()`), OLED helpers (`GyverOLED`), WS2812B RGB test (`RGB_Test()`), noise squelch filter (`NoiseFilterSquelch()`), and startup report (`ConfigureBoard()`, `DisplayBoardConfiguration()`).
* [`include/ATM90E3x.h`](include/ATM90E3x.h) & [`src/ATM90E3x.cpp`](src/ATM90E3x.cpp) — SPI driver (`200 kHz`, `SPI_MODE3`, `MSBFIRST`) supporting `ATM90E36_DEVICE` (selected by default via `ATM90DEVICE`) and `ATM90E32_DEVICE`.
* [`Example Output E36.md`](Example%20Output%20E36.md) — Sample USB Serial and RS485 output capture from a ~300 W resistive load test.

### Startup Sequence (`setup()`)
1. **Serial & RS485 Init:** Opens USB `Serial` at `115200` baud (`8N1`) and RS485 `Serial1` at `9600` baud (`RXLP = GPIO1`, `TXLP = GPIO0`, `ENLP = GPIO23`).
2. **Board & I2C Auto-Config (`ConfigureBoard()`):** Configures `User_Button` (`GPIO28`, `INPUT_PULLUP`) and outputs (`OPTO_OUT = GPIO25`, `GPO_PWM = GPIO26`, `USER_LED = GPIO14`, `ENLP = GPIO23`), initializes I2C (`SDA = GPIO2`, `SCL = GPIO3`), and scans `0x01–0x7E` to report attached devices (such as `ADS1115`, `TMP102`, `EEPROM`, `DS3231SN`, and OLED at `0x3C`/`0x3D`, which auto-enables `OLED_Enabled`). Prints the ESP32-C5 eFuse MAC Serial ID, firmware version (`260703`), and `LocationName` (`"Test"`).
3. **RGB LED Self-Test (`RGB_Test()`):** Cycles the onboard WS2812B NeoPixel (`GPIO27`) through Red → Green → Blue → White → Off (`100 ms` steps).
4. **ATM90E36A Init (`eic.begin(...)`):** Connects over SPI (`SCLK = GPIO10`, `MISO = GPIO9`, `MOSI = GPIO8`, `CS_ATM = GPIO7`), soft-resets the chip, writes default 50 Hz calibration gains (`LineFreq = 389`, `PGAGain = 0x5555`, `VoltageGain1–3 = 20200`, `CurrentGainCT1–3 = 33500`, `IgainN = 0xFD7F`), prints `SysStatus0/1` and `MeterStatus0/1` (flagging an error if `SysStatus0` reads `0x0000` or `0xFFFF`), and outputs an initial register snapshot.

### Continuous Loop (`loop()`)
* **RS485 Output (`Serial1`, `9600` baud):** Transmits `LineVoltage1`, `LineCurrentCT1`, and `"Hello World - Test"` each cycle.
* **GPIO & Status LED Pulse Test:** Pulses `OPTO_OUT` (`GPIO25`), `GPO_PWM` (`GPIO26`), `USER_LED` (`GPIO14`, active-low), and `ENLP` (`GPIO23`, active-low) for `50 ms` each.
* **ATM90E36A Metering Readout (`EnableBasicLoop = true`):** Reads and prints noise-squelched values over USB Serial every `LoopDelay` (`1 s` default):
  * *Top-Level View (`EnableTopLevelView = true`, default):* Mains RMS Voltage (`V1–V3` + average or split total), RMS Current (`CT1–CT3`, `CTN`, total), Calculated Total Power (`V×I`), Chip Temperature (°C), and Mains Frequency (Hz).
  * *Full View (`EnableTopLevelView = false`):* Adds Active Power (`CT1–CT3` & total with Import/Export tagging), Reactive Power, Apparent Power, Power Factor, Phase Angle, Voltage Harmonics (`THDNU`), and Current Harmonics (`THDNI`).
* **Optional OLED Readout (`EnableOLEDLoop = true`):** When an I2C OLED (`SSD1306_128x32` default in `include/Hardware.h`) is detected, cycles through `CT1–CT3` showing `LineVoltage1`, active power in Watts, and `Impt`/`Expt`/`Zero` direction (or `"Please Chk Line Volts"` if voltage ≤ 80 V).
* **LoRa SX1262 Safety:** LoRa configuration and transmission are intentionally omitted from this firmware to protect the RF power amplifier (PA) when running without an antenna. See the [GitHub Code Folder](https://github.com/DitroniX/IPEM-Plus-ESP32-C5-LoRa-LoRaWAN-IoT-Mains-Power-Energy-Monitor/tree/main/Code) for dedicated LoRa examples.

### Default Metering & Baseline Test Setup
* **Phase Mode (`include/ATM90E3x.h`):** Ships with `ATM_SINGLEVOLTAGE = false` and `ATM_SPLITPHASE = false` (multi-channel `V1–V3` readout). Set `ATM_SINGLEVOLTAGE = true` for single-phase bridged voltage calculations, or `ATM_SPLITPHASE = true` for USA 120/240 V split-phase.
* **Calibration Baseline (`include/Hardware.h`):** Tuned for 50 Hz mains (`LineFreq = 389`; use `4485` for 60 Hz), an isolated **Greenbrook DAT01A** bell transformer on the 12 V AC tap (~18–19 V RMS AC, `VoltageGain = 20200` for 240 V / `9700` for 120 V), and **YHDC SCT013-000** (`100 A / 50 mA`) CT clamps (`CurrentGain = 33500`).
* **Test Load:** Known resistive load (e.g., 300 W) on `CT1`–`CT3` around a single live conductor.

---

## 2. PlatformIO Setup & Configuration Options

This project is built with **PlatformIO** in VS Code using the `pioarduino` ESP32-C5 platform.

1. Open the `FliX Lite Development Code for IPEM Plus` folder directly in VS Code (so `platformio.ini` is at the workspace root).
2. Let PlatformIO download the `pioarduino` toolchain and `lib_deps` (`GyverOLED`, `Adafruit NeoPixel`), then click **Build** / **Upload**.
3. Open the Serial Monitor at **`115200` baud**. Full setup notes are available on the [PlatformIO ESP32-C5 Wiki](https://ditronix.github.io/projects/ipem-plus/PlatformIO-ESP32%E2%80%90C5.html).

### Key Switches (`include/Hardware.h`)

| Switch | Description | `v260703` Default |
| :--- | :--- | :--- |
| `EnableBasicLoop` | Prints ATM90E36A readings continuously in `loop()` (set `false` to print once per reset). | `true` |
| `EnableTopLevelView` | Minimizes serial output to top-level voltage/current/power values when `true`. | `true` |
| `EnableDisplayBoardConfiguration` | Prints board and software configuration details on startup when `DisplayFull` is `true`. | `false` |
| `EnableOLEDLoop` | Enables periodic OLED updates (auto-overridden by I2C scan if no OLED is detected). | `false` |
| `LoopDelay` | Delay in seconds between loop iterations. | `1` |

---

## 3. Safety & Galvanic Isolation

> **WARNING:** **Never connect high-voltage mains AC (80–240 V) directly to the IPEM Plus board.**

All AC voltage monitoring uses **external galvanically isolated low-voltage AC transformers** (such as a double-insulated bell/chime transformer) to step mains voltage down to **8–19 V RMS AC** before reaching the board's screw terminals.

![IPEM Plus AC Input Isolation and Configurations](docs/images/IPEM%20Plus%20AC%20Input.png)

### Reference Transformer Specifications (`Transformer Info.txt`)

```text
Example Double Insulated Bell Chime Transformer: Part Number DAT01A (Greenbrook.co.uk)
In-built thermal cut-out, short circuit and overload protection (self-resetting). 4/8/12V AC Output @ 1A.
Datasheet: [https://www.greenbrook.co.uk/dat01a](https://www.greenbrook.co.uk/dat01a)

Mains Input: 246.2 V RMS AC
Secondary Output:
  4V tap  =  6.40 V RMS AC
  8V tap  = 12.80 V RMS AC (16.43 V DC rectified)
  12V tap = 19.23 V RMS AC

The 12V output setting performs best and the IPEM Plus ATM90E36 VP input is designed for this.
Note: IPEM Plus AP SMPS Regulator Input Voltage, Absolute Max: 32 V DC
```

*(Note: On schematic `1.2606.104P` Sheet 2, the `AP63203` 3.3 V buck SMPS IC lists a 35 V max input rating, while the board design limit is 32 V DC absolute max.)*

---

## 4. Board Terminal Connections

![IPEM Plus Terminal Connections](docs/images/IPEM%20Plus%20-%20Terminal%20Connections.png)

### Left-Side Terminals (Power, AC Voltage Sense, ADC/GPIO, RS485)
* **Orange Terminal Block (`TB2-OR` — Board Power Input):** `DC + Supply` (5–20 V DC), `Board GND`
* **Grey Terminal Blocks (`TB5`, `TB6` — Low-Voltage AC Voltage Sense Inputs, 8–19 V RMS AC):**
  * `AC_V3 Input` (`TB5` pin 1)
  * `AC_V2 Input` (`TB5` pin 2)
  * `AC_V1 Input` (`TB6` pin 1)
  * `Board GND` / Common (`TB6` pin 2)
* **Green Terminal Block (`TB4`):** `ADC2 Input` (0–60 V / max 75 V via divider), `ADC3 Input`, `GP14` (3.3 V In/Out)
* **Black Terminal Block (`TB1`, `TB3-BK`):** `RS485 A`, `RS485 B`, `Board GND`

### Right-Side Terminals (Current Sensors, OPTO Out, FET Out)
* **Grey Terminal Blocks (`TB7`–`TB10` — Differential Current Inputs for CT Clamps or Rogowski Coils):**
  * **Channel 1 (Phase A, `TB10`):** `1 P Input` (`IN_1_P`), `1 N Input` (`IN_1_N`)
  * **Channel 2 (Phase B, `TB9`):** `2 P Input` (`IN_2_P`), `2 N Input` (`IN_2_N`)
  * **Channel 3 (Phase C, `TB8`):** `3 P Input` (`IN_3_P`), `3 N Input` (`IN_3_N`)
  * **Channel 4 (Neutral, `TB7`):** `4 P Input` (`IN_4_P`), `4 N Input` (`IN_4_N`)
* **Top Green Block (`TB2-GN`):** Isolated `OPTO Out Collector` / `Emitter`
* **Bottom Green Block (`TB3-GN`):** `GP15 FET/TXEN Out` / `Board GND`

---

## 5. Powering the IPEM Plus

The IPEM Plus can be powered via:
1. **USB-C** (`+VBUS`) — sufficient for flashing and bench testing without AC mains connected,
2. **DC Supply** (`TB2-OR`, 5–20 V DC), or
3. **AC Voltage Sense Input (`AC_V1`)** by fitting the **`AC to DC` jumper (`JP32`)**.

All three power paths are **Schottky-diode protected** (`D10`, `D17` `RB168VAM150` on schematic `1.2606.104P` Sheet 2) before feeding the `AP63203` 3.3 V buck SMPS regulator.

![IPEM Plus AC and DC Power](docs/images/IPEM%20Plus%20-%20AC%20-%20DC%20Power.png)

![IPEM Plus Default Jumpers AC Power](docs/images/IPEM%20Plus%20-%20Default%20Jumpers%20AC%20Power.png)

---

## 6. AC Voltage Wiring & Jumper Configurations

Ensure all **2 mm jumpers** are fitted according to your mains installation (full reference on the [Jumper Configurations Wiki](https://ditronix.github.io/projects/ipem-plus/Jumper-Configurations.html)):

| AC System | Transformer Wiring | Left `AC Phases` Jumpers (`JP30`: `1+2`, `JP31`: `2+3`) | Top-Right `Split Phs` Jumpers (`JP18,19,22,23,26,27`) |
| :--- | :--- | :--- | :--- |
| **Single Phase** *(Default)* | 1 transformer across `AC_V1` and `Board GND` | **Fit both** (`1+2` and `2+3`) to bridge `V1`–`V2`–`V3` | **NOT fitted** |
| **Dual / Split Phase** (e.g., 120/240 V) | 2 transformers: L1 → `AC_V1`, L2 → `AC_V3`, returns → `Board GND` (`AC_V2` unused) | **NOT fitted** | **Fit all 6** (grounds/disables `V2`, `I2`, and `I4` inputs) |
| **Three Phase** (3P3W / 3P4W) | 3 transformers: L1 → `AC_V1`, L2 → `AC_V2`, L3 → `AC_V3`, returns → `Board GND` | **NOT fitted** | **NOT fitted** |

### Single Phase Jumpers
![Single Phase Voltage Jumpers](docs/images/IPEM%20Plus%20-%20Default%20Jumpers%20Single%20Phase%20Voltage.png)

### Dual / Split Phase Jumpers
![Split Phase Voltage Jumpers](docs/images/IPEM%20Plus%20-%20Default%20Jumpers%20Split%20Phase%20Voltage.png)

### Three Phase Jumpers
![Three Phase Voltage Jumpers](docs/images/IPEM%20Plus%20-%20Default%20Jumpers%20Three%20Phase%20Voltage.png)

---

## 7. AC Current Sensors (CT Clamps & Rogowski Coils)

![IPEM Plus Current Monitoring Options](docs/images/IPEM%20Plus%20-%20Current%20Monitoring.png)

Clamp each current sensor around a **single live conductor** (never around both Live and Neutral together) and wire its leads to the `P` and `N` screw terminals for Channels `1`–`3` (and optionally Neutral `4`).

![CT Clamp Connected to Consumer Unit Tails](docs/images/IPEM%20Plus%20CT%20Clamp%20connected%20to%20Consumer%20Unit%20Tails.jpg)

Each of the 4 channels has a bank of 3-pin jumpers (`CT` vs. `RCT`) next to the screw terminals:

### Option A: CT Current Clamps (Default)
* **Supported example:** Current-output CT such as YHDC `SCT013-000` (0–100 A / 0–50 mA, 1:2000 ratio, built-in TVS protection diode; see [`YHDC SCT013 CT Current Clamp Datasheet.pdf`](docs/datasheets/YHDC%20SCT013%20CT%20Current%20Clamp%20Datasheet.pdf)).
* **Jumper position:** Fit jumpers on the **Top Pins (`CT`)** (`1–2`).
* **Hardware behavior:** Switches onboard **2.4 Ω** (`2R4`) burden resistors across the differential input legs to convert CT secondary current into a differential AC voltage.

![Configuration for CT Current Clamps](docs/images/IPEM%20Plus%20-%20Default%20Jumpers%20CT%20Current%20Clamps.png)

### Option B: Rogowski Coils (`di/dt` Current Sensors)
* **Supported examples:** Pulse Electronics `PA3202NL` (`416 µV/A` @ 50 Hz, `500 µV/A` @ 60 Hz; see [`PA320xNL_Series_DS.pdf`](docs/datasheets/PA320xNL_Series_DS.pdf)), `MRC-16/24/36` ([`Rogowski MRC 16 24 36 Datasheet.pdf`](docs/datasheets/Rogowski%20MRC%2016%2024%2036%20Datasheet.pdf)), `ESCT-RC24`. Ideal for high currents (~30 A to ~300 kA+).
* **Jumper position:** Fit jumpers on the **Bottom Pins (`RCT`)** (`2–3`).
* **Hardware & firmware behavior:** Bypasses the 2.4 Ω burden resistors so the Rogowski `di/dt` voltage feeds directly into the RC filter and ATM90E36A pins. In firmware, enable the ATM90E36A's internal `di/dt` integrator by setting `didtEn` (bit 10) in register `MMode0` (`0x33`).

![Configuration for Rogowski Coils](docs/images/IPEM%20Plus%20-%20Default%20Jumpers%20Rogowski%20Coils.png)

---

## 8. How IPEM Plus Reads & Processes AC

AC measurement happens in three stages: **Analog Front-End Attenuation**, **ATM90E36A ADC Sampling & DSP**, and **ESP32-C5 SPI/DMA Readout**.

![ATM90E36A Block Diagram](docs/images/ATM90E36A%20Block%20Diagram.png)

### Stage 1: Analog Front-End (Signal Conditioning)
From Sheet 2 of schematic `1.2606.104P`:
* **Voltage Channels (`AC_V1`–`AC_V3`):** Each 8–19 V RMS AC input passes through a **100 kΩ / 1 kΩ** resistive divider (~101:1 attenuation) and `18 nF` filter capacitors referenced to `GNDA`, feeding `V1P/V1N`–`V3P/V3N`.
* **Current Channels (`IN_1`–`IN_4`):** CT burden voltage (across `2.4 Ω` in `CT` mode) or Rogowski `di/dt` voltage (in `RCT` mode) passes through `1 kΩ` series resistors and `18 nF` capacitors into differential inputs `I1P/I1N`–`I4P/I4N`.
* **ATM90E36A ADC Input Limits:** Up to `720 mVrms` differential at PGA = 1 (`360 mVrms` at PGA = 2, `180 mVrms` at PGA = 4).

### Stage 2: 7-Channel Sigma-Delta ADCs & Embedded DSP (`ATM90E36A`)
* **Power Mode (`PM0`, `PM1`):** Default jumpers on the lower pins set `PM1:PM0 = 11` (**Normal Mode**), activating all ADCs, DSP, metering, and DFT blocks.
  ![ATM90E36 Power Modes](docs/images/IPEM%20Plus%20-%20Default%20Jumpers%20ATM90E36%20Power%20Modes.png)
* **Sampling:** Driven by a **16.384 MHz** crystal and **1.2 V** internal reference, **7 independent 2nd-order sigma-delta ADCs** simultaneously sample all 3 voltage and 4 current channels at **8 kHz** (2 kHz bandwidth).
* **DSP Calculations:** Averages measurements over 16 phase-voltage cycles (~320 ms at 50 Hz, ~3 Hz update rate) and integrates instantaneous power at 1 MHz for energy metering.

#### Key ATM90E36A Registers & IPEM Plus Defaults
Compiled from [`IPEM Plus ATM90E36 Registers.pdf`](docs/datasheets/IPEM%20Plus%20ATM90E36%20Registers.pdf) and [`Atmel M90E36A Datasheet (Annotated).pdf`](docs/datasheets/Atmel%20M90E36A%20Datasheet%20%28Annotated%29.pdf):

| Register Group | Address(es) | Name(s) | Function / Scale / IPEM Plus Default |
| :--- | :--- | :--- | :--- |
| **Config & Gain** | `0x30`–`0x3B` | `ConfigStart`, `PLconstH/L`, `MMode0`, `MMode1`, `CSZero` | Defaults: `MMode0 = 0x0185`, `MMode1 = 0x5555`, `PLconstH = 0x0861`, `PLconstL = 0xC468`, `CSZero = 0x41C5` |
| **Meas. Calibration** | `0x60`–`0x6F` | `UGainCT1..3`, `IGainCT1..3`, `IgainN`, `CSThree` | Defaults: `UGainCT1..3 = 0x4EE8`, `IGainCT1..3 = 0x82DC`, `IgainN = 0xFD7F`, `CSThree = 0x7A38` |
| **Energy (R/C)** | `0x80`–`0x94`, `0xA0`–`0xAF` | `APenergyT/CT1..3`, `ANenergyT/CT1..3`, `RP/RN`, `SA/S/SV`, Fund/Harm | Forward/reverse active, reactive, apparent, fundamental & harmonic energy (0.1 or 0.01 CF/LSB; cleared on read); `CF1`–`CF4` pulse onboard LEDs (`A`, `R`, `F`, `H`) |
| **Power & PF** | `0xB0`–`0xBF`, `0xC0`–`0xCB`, `0xD0`–`0xD7` | `PmeanT/A/B/C`, `Qmean*`, `SAmean*`, `PFmean*`, `Pmean*F/H` | Active (1 W/LSB per phase, 4 W/LSB total), Reactive (1 var/LSB), Apparent (1 VA/LSB), PF (0.001/LSB, `-1.000` to `+1.000`) |
| **RMS Voltage & Current** | `0xD8`–`0xDF`, `0xE9`–`0xEF` | `UrmsA/B/C`, `IrmsA/B/C`, `IrmsN1`, `IrmsN0` (+ `*LSB`) | `Urms*`: 0.01 V/LSB; `Irms*`: 0.001 A/LSB (`IrmsN1` = sampled Neutral ADC, `IrmsN0` = calculated `Ia+Ib+Ic`) |
| **Grid Quality & Temp** | `0xF1`–`0xFF` | `THDNU*`, `THDNI*`, `Freq`, `PAngle*`, `Temp`, `Uangle*` | `Freq`: 0.01 Hz/LSB; `PAngle*`/`Uangle*`: 0.1°/LSB (`-180.0°` to `+180.0°`); `THDN*`: 0.01%/LSB; `Temp`: 1 °C/LSB |
| **Harmonic DFT Engine** | `0x100`–`0x1D1` | `AI_HR2..32`, `AV_HR2..32`, `BI_*`, `CI_*`, `*_THD`, `*_FUND` | 2nd–32nd order harmonic ratios (`Reg / 163.84` %) and THD over 0.5 s DFT window (2 Hz bin resolution) |

*(Note: Calibration/configuration blocks `0x30`–`0x6F` are protected by Start registers `0x30`/`0x40`/`0x50`/`0x60` and checksums `CS0`–`CS3`. Write `0x5678` to unlock/reset a block, program registers and checksum, then write `0x8765` to enable metering and checksum verification.)*

### Stage 3: ESP32-C5 Readout via SPI (or DMA)
With the `DMA | SPI` jumper in its default **SPI** position (`DMA_CTRL` low), the ATM90E36A operates as a 4-wire **SPI Slave** (up to 1.2 Mbps) connected to the ESP32-C5:

![ATM90E36 DMA SPI Control](docs/images/IPEM%20Plus%20-%20Default%20Jumpers%20ATM90E36%20DMA%20SPI%20Control.png)

![IPEM Plus Pin Matrix](docs/images/IPEM%20Plus%20Pin%20Matrix.png)

* **SPI Pin Mapping (ESP32-C5 ↔ ATM90E36A):**
  * `GPIO10` → `SPI-CLK` (`SCLK`)
  * `GPIO8` → `SPI_MOSI` (`SDI`)
  * `GPIO9` ← `SPI_MISO` (`SDO`)
  * `GPIO7` → `/SPI-CS1 (ATM)` (`CS`)
* **SPI Frame Format:** 32 SCLK cycles per transaction (`CS` low) — Bit 31: Access (`1` = Read, `0` = Write); Bits 30–16: 15-bit register address (lower 10 bits decoded); Bits 15–0: 16-bit data.
* **Optional DMA Mode:** Moving the `DMA | SPI` jumper to **DMA** (`DMA_CTRL` high) switches the ATM90E36A to **SPI Master Mode**, continuously streaming raw 8 kHz ADC samples from selected channels (`I4, I1, V1, I2, V2, I3, V3`) via `DMACtrl` (`0x0E`).

---

## 9. Production Schematics (`1.2606.104P`)

### Sheet 1: ESP32-C5 MCU, LoRa SX1262, RS485, ADC, Expansion & USB
![IPEM Plus Schematic Page 1](docs/images/IPEM%20Plus%20ESP32-C5%20SX1262%20E22-900M22S%20LoRa%201.2606.104P%20Schematic%20pg1.png)

### Sheet 2: ATM90E36A Polyphase Metering, Current/Voltage Inputs & Power SMPS
![IPEM Plus Schematic Page 2](docs/images/IPEM%20Plus%20ESP32-C5%20SX1262%20E22-900M22S%20LoRa%201.2606.104P%20Schematic%20pg2.png)

---

## 10. Updates, Acknowledgements & Resources

### FliX Updates
* **`260703`** — FliX Lite Development Code update for IPEM Plus (`ATM90E36A` / `ESP32-C5`)
* **`260527`** — Initial release for IPEM Plus `ATM90E36`

*This firmware is OPEN SOURCE and distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.*

### Acknowledgements
* Base `ATM90E36` register formulation based on the original groundwork by **Tisham Dhar (`whatnick`)** — ATM90E36 Energy Monitor Core.
* VS Code / PlatformIO port, `ATM90E36` register integration, bring-up firmware, software routines, and Wi-Fi/IoT integrations by **Dave Williams (DitroniX)**.

### Further Information & Reference Links

| Project Resources | Documentation & Support |
| :--- | :--- |
| [IPEM Plus Main Repo](https://github.com/DitroniX/IPEM-Plus-ESP32-C5-LoRa-LoRaWAN-IoT-Mains-Power-Energy-Monitor) | [Wiki Home](https://ditronix.github.io/projects/ipem-plus/) · [Product Brochure](https://ditronix.github.io/projects/ipem-plus/brochure/) |
| [Code Examples](https://github.com/DitroniX/IPEM-Plus-ESP32-C5-LoRa-LoRaWAN-IoT-Mains-Power-Energy-Monitor/tree/main/Code) | [CT Clamps](https://ditronix.github.io/projects/ipem-plus/AC-Current-and-Power---CT-Clamps) · [Rogowski Coils](https://ditronix.github.io/projects/ipem-plus/AC-Current-and-Power---Rogowski-Coils) |
| [Datasheets & Information](https://github.com/DitroniX/IPEM-Plus-ESP32-C5-LoRa-LoRaWAN-IoT-Mains-Power-Energy-Monitor/tree/main/Datasheets%20and%20Information) | [ATM90E36A Example Values](https://ditronix.github.io/projects/ipem-plus/ATM90E36A-firmware-example-values) · [Register Reference](https://ditronix.github.io/projects/ipem-plus/ATM90E36-Registers) |
| [Certification Records](https://github.com/DitroniX/IPEM-Plus-ESP32-C5-LoRa-LoRaWAN-IoT-Mains-Power-Energy-Monitor/tree/main/Certification) | [Discussions](https://github.com/DitroniX/IPEM-Plus-ESP32-C5-LoRa-LoRaWAN-IoT-Mains-Power-Energy-Monitor/discussions) · [Issues](https://github.com/DitroniX/IPEM-Plus-ESP32-C5-LoRa-LoRaWAN-IoT-Mains-Power-Energy-Monitor/issues) · [Contact DitroniX](https://ditronix.net/pages/contact) |

[Hackster](https://www.hackster.io/DitroniX) · [X / Twitter](https://twitter.com/DitroniX) · [LinkedIn](https://www.linkedin.com/in/g8puo/) · [Support the STEM Projects](https://www.buymeacoffee.com/DitroniX)

**Dave Williams · Maidstone, UK** — Electronics engineer, software developer, R&D support, RF engineering, product certification and testing, and STEM ambassador.

### STEM
**Supporting [STEM Learning](https://www.stem.org.uk/)** — *Life is one long exciting learning curve, help others by setting the seed to knowledge.*

<p align="center">
  <a href="https://www.stem.org.uk/"><img src="https://raw.githubusercontent.com/DitroniX/DitroniX/main/Files/STEM%20Learning.png" alt="DitroniX supporting STEM Learning" width="49%"></a>
  <img src="https://raw.githubusercontent.com/DitroniX/DitroniX/main/Files/STEM%20Ambassadors%20Volunteer.png" alt="STEM Ambassadors Volunteer" width="49%">
</p>