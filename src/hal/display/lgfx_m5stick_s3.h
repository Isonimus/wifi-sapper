/**
 * @file lgfx_m5stick_s3.h
 * @brief Explicit LovyanGFX device config for the M5Stack StickS3 panel (ADR-0002 #2, #5).
 *
 * Device-only: pulls LovyanGFX and is never compiled into the native test build. Like the Cardputer, the
 * Plus2, and the T-embed, the StickS3 is brought up through LovyanGFX directly, not M5GFX/M5Unified, so the
 * portable path is the one exercised (ADR-0002 #5).
 *
 * The SPI and control GPIOs are M5's documented StickS3 pinout (ST7789P3 1.14" 135x240):
 * MOSI 39, SCLK 40, CS 41, DC 45, RST 21, BL 38. The panel-parameter quantities (memory window, offsets,
 * inversion, RGB order) are seeded from the Cardputer's confirmed 135x240 ST7789 config (same glass family:
 * offset_x 52, offset_y 40, invert true, rgb_order false) because this is the closest tested sibling. These
 * are exactly the ADR-0002 §5 quantities that must be measured on the real panel, so they are CONFIRMED/TUNED
 * with the panel probe (SAPPER_TEST_PANEL -> verify:device, ADR-0041/0042); adjust the offsets/invert/
 * rgb_order here if the proof frame clips or mis-colours. The profile uses rotation 1 to present 240x135. As
 * on the other boards the backlight must be switched on with setBrightness() after init() or the panel stays
 * black.
 */
#pragma once

#define LGFX_USE_V1
#include <LovyanGFX.hpp>

namespace sapper {

class LGFX_M5StickS3 : public lgfx::LGFX_Device {
    lgfx::Panel_ST7789 _panel;
    lgfx::Bus_SPI _bus;
    lgfx::Light_PWM _light;

public:
    LGFX_M5StickS3() {
        {
            auto cfg = _bus.config();
            cfg.spi_host = SPI2_HOST;    // FSPI on the S3, as the T-embed uses
            cfg.spi_mode = 0;
            cfg.freq_write = 40000000;
            cfg.freq_read = 16000000;
            cfg.spi_3wire = true;
            cfg.use_lock = true;
            cfg.dma_channel = SPI_DMA_CH_AUTO;
            cfg.pin_sclk = 40;           // M5 StickS3 LCD SCLK
            cfg.pin_mosi = 39;           // LCD MOSI/SDA
            cfg.pin_miso = -1;
            cfg.pin_dc = 45;             // LCD DC
            _bus.config(cfg);
            _panel.setBus(&_bus);
        }
        {
            auto cfg = _panel.config();
            cfg.pin_cs = 41;             // LCD CS
            cfg.pin_rst = 21;            // LCD RST
            cfg.pin_busy = -1;
            cfg.memory_width = 240;      // ST7789 controller RAM
            cfg.memory_height = 320;
            cfg.panel_width = 135;       // physical portrait glass; rotation 1 presents 240x135
            cfg.panel_height = 240;
            cfg.offset_x = 52;           // seeded from the Cardputer 135x240 ST7789; confirm via the panel probe
            cfg.offset_y = 40;
            cfg.offset_rotation = 0;
            cfg.readable = false;
            cfg.invert = true;           // ST7789 on this glass family is inverted
            cfg.rgb_order = false;
            cfg.dlen_16bit = false;
            cfg.bus_shared = false;
            _panel.config(cfg);
        }
        {
            auto cfg = _light.config();
            cfg.pin_bl = 38;             // LCD BL
            cfg.invert = false;
            cfg.freq = 256;
            cfg.pwm_channel = 7;
            _light.config(cfg);
        }
        _panel.setLight(&_light);
        setPanel(&_panel);
    }
};

}  // namespace sapper
