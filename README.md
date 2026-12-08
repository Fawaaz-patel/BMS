# ESP32 Battery Management System (BMS)

## Project Overview
An ESP32-based Battery Management System developed using Wokwi to simulate and monitor a four-cell battery pack.

## Features
- Cell voltage monitoring using four potentiometers
- Minimum, maximum, and average voltage calculations
- Cell imbalance and trend analysis
- Battery fault detection and protection states
- Simulated software relay protection
- LCD status display
- Wi-Fi and Blynk IoT monitoring
- Fault logging and battery risk assessment

## Hardware and Simulation
- ESP32 DevKit C V4
- Four potentiometers representing battery cells
- Red, yellow, and green LEDs
- 16×2 I2C LCD
- Wokwi simulator

## Project Files
- `sketch.ino` — ESP32 firmware
- `diagram.json` — circuit configuration
- `libraries.txt` — library dependencies, if applicable

## Wokwi Simulation
https://wokwi.com/projects/477303935123743745

## Notes
Cell voltages are manually adjusted using potentiometers. The relay is software-simulated; no physical relay feedback is implemented.
