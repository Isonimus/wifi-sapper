/**
 * @file m5pm1_power.cpp
 * @brief M5PM1 PMIC register sequence that powers the StickS3's LCD rail and latches the power-hold.
 *
 * The register addresses/values are ported from the hardware-verified Blockstream Jade M5StickS3 driver
 * (`main/power/m5pm1.inc`, which boots the ST7789P3 panel on real hardware); the register names in the
 * comments are that driver's. The minimum to light the panel is making GPIO2 an output (0x10) and driving
 * it high (0x11), but the full init below also disables the PMIC watchdog/idle-sleep (so it does not cut
 * power under our firmware) and sets the power-hold (0x07) so the unit stays on when running from the
 * 250 mAh battery rather than USB/VBUS (§4 power-hold board fact; the I2C analogue of the Plus2 GPIO latch).
 */
#include "hal/power/m5pm1_power.h"

#include <Arduino.h>
#include <Wire.h>

namespace sapper {
namespace {

constexpr uint8_t kM5Pm1Addr = 0x6E;  // 7-bit I2C address (Jade M5PM1_ADDR)
constexpr int kM5Pm1Sda = 47;         // shared I2C bus SDA on the StickS3
constexpr int kM5Pm1Scl = 48;         // shared I2C bus SCL

void writeReg(uint8_t reg, uint8_t value) {
    Wire.beginTransmission(kM5Pm1Addr);
    Wire.write(reg);
    Wire.write(value);
    Wire.endTransmission();
}

}  // namespace

void m5pm1PowerInit() {
    Wire.begin(kM5Pm1Sda, kM5Pm1Scl);
    writeReg(0x09, 0x00);  // I2C_CFG: disable the I2C idle-sleep timeout
    writeReg(0x0A, 0x00);  // WDT_CNT: disable the PMIC watchdog (it must not reset/cut us)
    writeReg(0x06, 0x07);  // PWR_CFG: enable CHG + DCDC5V + LDO3V3
    writeReg(0x07, 0x64);  // HOLD_CFG: hold BOOST/LDO/GPIO2 output state => power-hold on battery
    writeReg(0x16, 0x00);  // GPIO_FUNC0: GPIO2/GPIO3 as plain GPIO
    writeReg(0x13, 0x00);  // GPIO_DRV: push-pull drive
    writeReg(0x10, 0x0C);  // GPIO_MODE: GPIO2 and GPIO3 as outputs
    writeReg(0x11, 0x04);  // GPIO_OUT: PYG2/GPIO2 high (L3B LCD rail ON), GPIO3 low (speaker amp off)
}

}  // namespace sapper
