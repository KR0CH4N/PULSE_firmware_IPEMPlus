# IPEM Plus (FliX Lite `v260703`) — Firmware Audit & Fix Reminders

> **Baseline:** Factory QA / bring-up firmware (`AppVersion = "260703"` in [`include/Hardware.h`](../include/Hardware.h)) for the **DitroniX IPEM Plus** (`ESP32-C5` + `ATM90E36A`).
>
> **Status:** Works out of the box for basic bench verification (`Voltage`, `Current`, `V × I`, I2C scan, LEDs, RS485 TX). Address the items below before relying on it for accurate sub-branch metering, energy logging, OLED monitoring, or IoT integration.

---

## Sub-Branch (< 200 W) Impact Note (`V × I` vs. Real Active Power)

Because [`ATM90E3x.cpp`](../src/ATM90E3x.cpp) returns **kW** for `ATM90E36` active power while [`src/main.cpp`](../src/main.cpp) passes a `0.2` squelch threshold (originally written for `ATM90E32` **Watts**), any real active power below **200 W (`0.20 kW`)** is forced to `0.00 kW`.

### Example: 100 W Resistive Load at 230 V AC (`~0.435 A`) on `CT1`

| Reading | Actual Load | What FliX Lite Reports | Why |
| :--- | :--- | :--- | :--- |
| **Voltage (`V1`)** | `230 V` | `230.00 V` | `1 V` squelch threshold — works fine. |
| **Current (`CT1`)** | `0.435 A` | `0.44 A` | `0.02 A` squelch (~4.6 W) — works fine. |
| **Calculated Power (`V × I`)** | `100 W` | `101.20 W` | Computed in software (`V × I`); ignores power factor & direction. |
| **Active Power (`CT1` & Total)** | `100 W` | **`0.00 kW (ZERO)`** | `0.10 kW <= 0.2` threshold → **zeroed out**. |
| **OLED Power** *(if enabled)* | `100 W` | **`1: 0 W` / `Zero`** | Uses `ActivePowerImport/ExportCTx`, which is zeroed out. |
| **Apparent Power (`CT1`)** | `100 VA` | **`0.10 VA`** *(wrong unit)* | Returns `kVA` mislabeled as `VA` in `10 VA` steps; `<= 20 VA` becomes `0.00`. |

* **Threshold jump:** Between `0 W` and `~204 W`, Active Power stays stuck at `0.00 kW`; at `~205 W` (`roundf(0.205 * 100) / 100 = 0.21`), it jumps straight from `0.00 kW` to `0.21 kW`, stepping in coarse `10 W` (`0.01 kW`) increments.
* **Why `V × I` is not a substitute for real Active Power (`W`):**
  * `V × I` is **Apparent Power (VA)**, not utility-billed **Active Power (`W = V × I × PF`)**. For typical sub-branch loads (LED drivers, fans, laptop/phone chargers, PCs, routers with `PF ≈ 0.5–0.7`), `V × I` significantly overestimates true Wattage (e.g., a 50 W load at `PF = 0.6` prints `~83 W`).
  * `V × I` is always positive, so it cannot indicate **Import vs. Export** direction (solar export or reversed CT clamp).
  * The **OLED loop** and any future **Home Assistant / MQTT / LoRa / kWh billing** integration require signed, accurate `ActivePower (W)`.

---

## 1. Critical — Metering & Math Bugs (`ATM90E36A` Accuracy)

- [ ] **Fix 200 W active-power deadband & `10 W` rounding step** — [`src/main.cpp` (L175, L203, L229, L256)](../src/main.cpp), [`src/ATM90E3x.cpp` (L345–L365)](../src/ATM90E3x.cpp)
  * **Problem:** `ATM90E36` getters return `kW`, while `NoiseFilterSquelch(..., 0.2)` expects `W` (causing a 200 W deadband and 2-decimal `0.01 kW = 10 W` rounding). Reactive/apparent power similarly have a `20 VAR` / `20 VA` deadband from the default `0.02` threshold.
  * **Fix:** Return **Watts (`W`), `VAR`, and `VA`** consistently on `ATM90E36` (matching `ATM90E32`), ideally reading the full 32-bit `Pmean` + `PmeanLSB` (`0xB0–0xCB`) registers for fractional Watt precision.

- [ ] **Compute dynamic ATM90E36 checksums, lock `*Start` registers, and apply `_igainN`** — [`src/ATM90E3x.cpp` (L797–L909)](../src/ATM90E3x.cpp)
  * **Problem:** `CSZero` (`0x4741`), `CSOne` (`0x0000`), `CSTwo` (`0x0000`), and `CSThree` (`0x02F6`) are hardcoded; `ConfigStart`/`CalStart`/`HaRMStart`/`AdjStart` are left at `0x5678` instead of finalized with `0x8765`; line 906 hardcodes `IgainN = 0xFD7F` instead of writing `_igainN`.
  * **Fix:** Implement the ATM90E36A checksum algorithm (high byte = XOR of register bytes, low byte = sum mod 256), write `_igainN` to `IgainN`, write computed `CS0–CS3`, finalize each block with `0x8765`, and verify with `calibrationError()`.

- [ ] **Read physical Channel 4 / Neutral ADC (`0xD8`) instead of calculated sum (`0xDC`)** — [`include/ATM90E3x.h` (L324)](../include/ATM90E3x.h), [`src/main.cpp` (L93–L94, L132)](../src/main.cpp)
  * **Problem:** `IRMSN` is defined as `0xDC` (`IrmsN0`, calculated vector sum `Ia + Ib + Ic`), not `0xD8` (`IrmsN1`, physical Channel 4 terminal `TB7`). Meanwhile, `LineCurrentCT4` is never assigned, so `CalculatedPowerCT4` is always `0.00 W`.
  * **Fix:** Add `#define IRMSN1 0xD8` (sampled Neutral/CT4 ADC) alongside `IRMSN0 0xDC` (calculated neutral), and wire `LineCurrentCT4` properly.

- [ ] **Fix unit labels for Active, Reactive, and Apparent Power in Serial output** — [`src/main.cpp` (L275–L313)](../src/main.cpp)
  * **Problem:** `CalculatedTotalActivePower` prints `W` (when values are `kW`), `ReactivePower` prints `VAR`/`W` (when values are `kVAR`), and `ApparentPower` prints `VA` (when values are `kVA`). See [`Example Output E36.md`](../Example%20Output%20E36.md) (`0.33 VA` instead of `0.33 kVA`).
  * **Fix:** Standardize getters to `W` / `VAR` / `VA` and match all print units accordingly.

- [ ] **Fix signed phase angle cast** — [`src/ATM90E3x.cpp` (L530–L544)](../src/ATM90E3x.cpp)
  * **Problem:** `GetPhaseCT1..3()` casts `PAngle` (`-180.0°` to `+180.0°`) to `unsigned short`, so negative phase angles wrap around and get zeroed out by `ValueMax = 180`.
  * **Fix:** Cast to `signed short` before dividing by `10.0`.

- [ ] **Add `/ 100.0` scaling to Voltage & Current THD+N getters** — [`src/ATM90E3x.cpp` (L495–L526)](../src/ATM90E3x.cpp)
  * **Problem:** `GetVHarmCT1..3()` and `GetCHarmCT1..3()` return raw register values without scaling (`0.01% / LSB`).
  * **Fix:** Divide by `100.0` to return `%`.

- [ ] **Fix kWh energy calculation & enable E36 reactive/apparent/harmonic getters** — [`src/ATM90E3x.cpp` (L584–L586, L631–L633)](../src/ATM90E3x.cpp)
  * **Problem:** `GetImportEnergy()` and `GetExportEnergy()` compute `(reg / 32) * 3600` (wrong formula), and reactive/apparent energy plus fundamental/harmonic power getters are `#if`-gated to `ATM90E32_DEVICE` only.
  * **Fix:** Use the correct `PLconst` / CF pulse-to-kWh scaling for `ATM90E36` and expose the shared E36 energy/power registers.

- [ ] **Fix `CalibrateVI()` switch fallthrough and averaging** — [`src/ATM90E3x.cpp` (L153–L202)](../src/ATM90E3x.cpp)
  * **Problem:** Missing `break;` statements in all 6 `switch (reg)` cases (always falls through to `IGainCT3`), sums 4 samples without dividing by 4, and uses `uint16_t` for intermediate `val` and `m * gain` (overflow risk).
  * **Fix:** Add `break;` to every case, use `uint32_t` intermediates, and divide the 4-sample sum by 4.

---

## 2. Runtime Logic Bugs

- [ ] **Add missing `ATM90E36_DEVICE && ATM_SPLITPHASE == true` init branch** — [`src/main.cpp` (L455–L480)](../src/main.cpp), [`include/ATM90E3x.h` (L413–L419)](../include/ATM90E3x.h)
  * **Problem:** Enabling `ATM_SPLITPHASE true` on `ATM90E36` skips `eic.begin(...)` completely and creates conflicting overload declarations in `ATM90E3x.h`.
  * **Fix:** Unify `begin()` signatures and add the `ATM90E36` split-phase call path.

- [ ] **Decouple OLED power updates from `EnableTopLevelView`** — [`src/main.cpp` (L161, L553–L660)](../src/main.cpp)
  * **Problem:** `ActivePowerImport/ExportCTx` are only read inside `if (EnableTopLevelView == false)`, so enabling `EnableOLEDLoop = true` with default settings makes the OLED always display `0 W Zero`.
  * **Fix:** Always read active power registers (separate data acquisition from serial printing verbosity).

- [ ] **Fix dangling `if (DisplayFull == true)` before `PowerFactorCT1`** — [`src/main.cpp` (L333–L339)](../src/main.cpp)
  * **Problem:** Missing braces cause `PowerFactorCT1` to be skipped when `DisplayFull == false`, while `CT2`/`CT3`/`Total` still execute.
  * **Fix:** Remove the stray `if (DisplayFull == true)` on line 333.

- [ ] **Fix I2C bus scanner device counter** — [`include/Hardware.h` (L442–L528)](../include/Hardware.h)
  * **Problem:** `nDevices++` runs on every scanned address (`1..126`) outside `if (error == 0)`, so it always reports `126` and never enters the `"No I2C devices found"` branch.
  * **Fix:** Move `nDevices++` inside `if (error == 0)` and print the header only when the first device is actually found.

- [ ] **Initialize `PosX` in `OLEDPrint()`** — [`include/Hardware.h` (L186–L227)](../include/Hardware.h)
  * **Problem:** `int PosX;` is uninitialized if `FontCentre == false`. Also simplify the redundant `if (OLED_Enabled == true || OLED_Enabled == true && EnableOLEDLoop == true)` in `InitialiseOLED()` (L232).
  * **Fix:** Initialize `int PosX = 0;` (or accept `PosX` as a parameter) and simplify the `InitialiseOLED()` condition to `if (OLED_Enabled)`.

- [ ] **Fix `Read32Register()` double-read bug** — [`src/ATM90E3x.cpp` (L99–L110)](../src/ATM90E3x.cpp)
  * **Problem:** Reads `regh_addr` twice and immediately discards the second read (`val = val_h << 16`).
  * **Fix:** Compare the two high-word reads and re-read if rollover occurred between reading high and low words.

---

## 3. Hardware & Peripheral Issues

- [ ] **Fix RS485 init check and `ENLP` TX/RX direction gating** — [`src/main.cpp` (L431–L433, L515–L543)](../src/main.cpp)
  * **Problem:** Line 432 checks `while (!Serial);` instead of `Serial1`, and `ENLP` (`GPIO23`) is pulsed as a 50 ms LED blink test *after* `Serial1.print()` instead of gating transceiver TX/RX around `Serial1.flush()`.
  * **Fix:** Verify RS485 transceiver polarity from schematic `1.2606.104P` Sheet 1, drive `ENLP` properly before TX and after `Serial1.flush()`, and remove the blink pulse when using RS485 for real communications.

- [ ] **Replace blocking `delay()` calls with non-blocking `millis()` timers** — [`src/main.cpp` (L525–L684)](../src/main.cpp)
  * **Problem:** LED blink delays (`4 × 50 ms`), OLED low-voltage warning (`1500 ms`), and `LoopDelay * 1000` stall the main loop.
  * **Fix:** Use non-blocking `millis()` scheduling before adding Wi-Fi, MQTT, Modbus, LoRa, or button handling.

- [ ] **Fix swapped GPIO comments in `ConfigureBoard()`** — [`include/Hardware.h` (L547–L555)](../include/Hardware.h)
  * **Problem:** `OPTO_OUT` (`GPIO25`) says `GP26` and `GPO_PWM` (`GPIO26`) says `GP25`.
  * **Fix:** Update comments to match the `#define` pin numbers.

---

## 4. Architecture & Maintainability (Before Adding IoT Features)

- [ ] **Split `include/Hardware.h` into `.h` declarations and `.cpp` implementation** — [`include/Hardware.h`](../include/Hardware.h)
  * **Problem:** Putting global variable definitions and non-inline functions in a header causes multiple-definition linker errors as soon as a second `.cpp` file includes it.
- [ ] **Clean up unused / placeholder code** — `User_Button` (`GPIO28`, configured but never polled), `TestRGB()`, `CalculateADCAverage()`, `MapValues()`, `DisplayBIN16()`, `DisplayHEX()`, `DCVoltage`, `PCBTemperature`, and empty `Wi-Fi Options` / `Software Options` startup banners.
- [ ] **Move calibration & settings out of hardcoded constants** — Persist `LineFreq`, phase mode, `VoltageGain1..3`, `CurrentGainCT1..3/N`, and energy accumulators in ESP32 NVS or the onboard I2C EEPROM (`0x50`).
- [ ] **Add drivers for onboard I2C peripherals (as needed)** — Currently `TMP102` (`0x4A`), `DS3231SN` RTC (`0x68`), `EEPROM` (`0x50`), and `ADS1115` (`0x49`) are only *detected* during the I2C scan, not read or used.
