# Arcs Mini 2 single-screen voice board

Experimental stationary voice companion, separate from `arcs_mini_v2_1` robot dog. See [SDK guide](../../docs/ARCS_MINI2_SDK.md) for product configuration, examples, screenshots, build and acceptance limits.

ST7789P3 240×240 RGB565: PA21 backlight PWM0/1, PA22 CS, PA23 DC, PA24 MOSI, PA25 SCK, PB09 reset; SPI0 20 MHz, DMA0. Audio retains channels 1/2/3, PA01 amplifier and left mic. PB04 function button, PB03 power latch. Verify actual wiring/AP before writes. Only update the CP application and preserve boot/AP/resources/KV; local readback is separate from physical display/audio acceptance. Battery curves and other board variants are not validated.
