# STM32 Weather Station

Bare-metal desk clock and weather display for the **NUCLEO-F446RE**, a 3.5" 480x320 **ILI9488** parallel TFT shield and an **ESP-01** (ESP8266) for Wi-Fi. It fetches the weather, forecast, air quality and time through [Open-Meteo](https://open-meteo.com/) every 10 minutes and runs without a PC. There is no HAL and no API key.

![Home screen at night and by day](docs/screen.png)

*Both screens were read back from the display memory at half resolution.*

## Features

- Clock and date in the location's own time zone, set from the web server's reply; keeps running if Wi-Fi drops
- Temperature, conditions with a day/night icon, humidity and wind
- Forecast for the next 3 days
- Air quality (US AQI), coloured by level
- Any location, set from the PC and kept in flash
- Reconnects by itself: if Wi-Fi is lost, the STM32 restarts the ESP-01 and retries about every 20 seconds
- Shows what is wrong on screen (no Wi-Fi, no internet, ESP-01 not answering)
- PC tool to join a hotspot, set the location or send AT commands through the STM32

## Wiring

The ESP-01 connects to the CN7 header. It needs **3.3 V only**, with a 100 to 470 uF capacitor across VCC and GND close to the module.

| ESP-01 | Nucleo | CN7 pin |
|---|---|---|
| TX | PC11 (USART3 RX) | 2 |
| RX | PC10 (USART3 TX) | 1 |
| VCC, CH_PD | 3V3 | 16 |
| GND | GND | 20 |

The shield plugs into the Arduino headers.

| TFT | MCU pin | | TFT | MCU pin |
|---|---|---|---|---|
| RD | PA0 (A0) | | D0 | PA9 |
| WR | PA1 (A1) | | D1 | PC7 |
| RS | PA4 (A2) | | D2 | PA10 |
| CS | PB0 (A3) | | D3 | PB3 |
| RST | PC1 (A4) | | D4 | PB5 |
| | | | D5 | PB4 |
| | | | D6 | PB10 |
| | | | D7 | PA8 |

## Build and flash

Needs Windows with STM32CubeIDE installed in `C:\ST`. The script uses its compiler and programmer.

```powershell
powershell -ExecutionPolicy Bypass -File stm32\build.ps1 -Flash
```

The first build also runs `stm32\font.ps1`, which renders the screen font from Segoe UI into `font.h`. That file is not in the repository; use `font.ps1 -Family "<name>"` for another installed font.

## Set up from the PC

Needs Python 3 and `pip install pyserial`. Set `PORT` at the top of `esp.py` to the ST-LINK virtual COM port.

```powershell
python esp.py join
python esp.py place 28.61 77.21 "New Delhi"
```

| Command | What it does |
|---|---|
| `scan` | List the networks the ESP-01 can see |
| `join` | Connect to a network; the password is stored only on the ESP-01 |
| `status` | Show the connection and IP address |
| `place LAT LON NAME` | Set the location |
| `refresh` | Update the display now |
| `weather LAT LON` | Print the weather on the PC |
| `at "AT+GMR"` | Send any AT command |
| `selftest` | Check the parsers without hardware |

Automatic updates pause until the PC has been quiet for a minute.

## Notes

- The ESP-01 runs its stock AT firmware (tested with 1.7.4) at 115200 baud and only supports 2.4 GHz.
- If `join` times out, check that the hotspot uses WPA2 and not WPA3.
- The weather request uses plain HTTP, so it is not encrypted.
- Between updates the clock runs from the STM32's internal oscillator (about 1% accurate), so it slowly drifts during a long Wi-Fi outage.

## Source layout

| File | Purpose |
|---|---|
| `stm32/main.c` | Firmware: display driver, ESP-01 link, clock, weather, PC commands |
| `stm32/f446re.ld` | Linker script; the last flash sector is kept for the saved location |
| `stm32/font.ps1` | Generates the screen font |
| `stm32/build.ps1` | Builds and flashes |
| `esp.py` | PC tool |

Weather data by [Open-Meteo.com](https://open-meteo.com/) (CC BY 4.0).
