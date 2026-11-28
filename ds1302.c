/*
 * Copyright (c) 2016 Ruslan V. Uss <unclerus@gmail.com>
 * Copyright (c) 2016 Pavel Merzlyakov <merzlyakovpavel@gmail.com>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holder nor the names of its contributors
 *    may be used to endorse or promote products derived from this software without
 *    specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/**
 * @file ds1302.c
 *
 * ESP-IDF driver for DS1302 RTC
 *
 * Ported from esp-open-rtos
 *
 * Copyright (c) 2016 Ruslan V. Uss <unclerus@gmail.com>\n
 * Copyright (c) 2016 Pavel Merzlyakov <merzlyakovpavel@gmail.com>
 *
 * BSD Licensed as described in the file LICENSE
 */
#include <freertos/FreeRTOS.h>
#include <string.h>
#include <esp_rom_sys.h>
#include "ds1302.h"

#define CH_REG   0x80
#define WP_REG   0x8e

#define CH_BIT     (1 << 7)
#define WP_BIT     (1 << 7)
#define HOUR12_BIT (1 << 7)
#define PM_BIT     (1 << 5)

#define CH_MASK ((uint8_t)(~CH_BIT))
#define WP_MASK ((uint8_t)(~WP_BIT))

#define CLOCK_BURST 0xbe
#define RAM_BURST   0xfe
#define RAM_REG     0xc0

#define SECONDS_MASK 0x7f
#define MINUTES_MASK 0x7f
#define HOUR12_MASK  0x1f
#define HOUR24_MASK  0x3f
#define DATE_MASK    0x3f
#define MONTH_MASK   0x1f
#define WEEKDAY_MASK 0x07

#define GPIO_BIT(x) (1ULL << (x))

#define CHECK(x) do { esp_err_t __; if ((__ = x) != ESP_OK) return __; } while (0)
#define CHECK_ARG(VAL) do { if (!(VAL)) return ESP_ERR_INVALID_ARG; } while (0)

static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
#define PORT_ENTER_CRITICAL portENTER_CRITICAL(&mux)
#define PORT_EXIT_CRITICAL portEXIT_CRITICAL(&mux)

static uint8_t bcd2dec(uint8_t val)
{
    return (val >> 4) * 10 + (val & 0x0f);
}

/* a nibble above 9 is not a BCD digit: a chip without a working backup cell
 * answers with 0xFF and the plain conversion would return 165 */
static bool bcd_valid(uint8_t val)
{
    return (val >> 4) <= 9 && (val & 0x0f) <= 9;
}

static uint8_t dec2bcd(uint8_t val)
{
    return ((val / 10) << 4) + (val % 10);
}

inline static esp_err_t chip_enable(ds1302_t *dev)
{
    CHECK(gpio_set_level(dev->ce_pin, 1));
    esp_rom_delay_us(4);
    return ESP_OK;
}

inline static esp_err_t chip_disable(ds1302_t *dev)
{
    return gpio_set_level(dev->ce_pin, 0);
}

inline static esp_err_t prepare(ds1302_t *dev, gpio_mode_t mode)
{
    CHECK(gpio_set_direction(dev->io_pin, mode));
    CHECK(gpio_set_level(dev->sclk_pin, 0));
    return chip_enable(dev);
}

inline static esp_err_t toggle_clock(ds1302_t *dev)
{
    CHECK(gpio_set_level(dev->sclk_pin, 1));
    esp_rom_delay_us(1);
    CHECK(gpio_set_level(dev->sclk_pin, 0));
    esp_rom_delay_us(1);
    return ESP_OK;
}

static esp_err_t write_byte(ds1302_t *dev, uint8_t b)
{
    for (uint8_t i = 0; i < 8; i++)
    {
        CHECK(gpio_set_level(dev->io_pin, (b >> i) & 1));
        CHECK(toggle_clock(dev));
    }
    return ESP_OK;
}

static esp_err_t read_byte(ds1302_t *dev, uint8_t *b)
{
    *b = 0;
    for (uint8_t i = 0; i < 8; i++)
    {
        *b |= gpio_get_level(dev->io_pin) << i;
        CHECK(toggle_clock(dev));
    }
    return ESP_OK;
}

/* A transaction must always end with CE low: leaving it high keeps the chip
 * selected and, after a read, its I/O pin driven. Every step stores its error
 * in @p err and the next step is skipped, the tail runs unconditionally. */
static esp_err_t end_transaction(ds1302_t *dev, esp_err_t err)
{
    PORT_EXIT_CRITICAL;

    esp_err_t disable_err = chip_disable(dev);
    return err == ESP_OK ? disable_err : err;
}

static esp_err_t read_register(ds1302_t *dev, uint8_t reg, uint8_t *val)
{
    esp_err_t err;

    PORT_ENTER_CRITICAL;
    if ((err = prepare(dev, GPIO_MODE_OUTPUT)) == ESP_OK
            && (err = write_byte(dev, reg | 0x01)) == ESP_OK
            && (err = prepare(dev, GPIO_MODE_INPUT)) == ESP_OK)
        err = read_byte(dev, val);
    return end_transaction(dev, err);
}

static esp_err_t write_register(ds1302_t *dev, uint8_t reg, uint8_t val)
{
    esp_err_t err;

    PORT_ENTER_CRITICAL;
    if ((err = prepare(dev, GPIO_MODE_OUTPUT)) == ESP_OK
            && (err = write_byte(dev, reg)) == ESP_OK)
        err = write_byte(dev, val);
    return end_transaction(dev, err);
}

static esp_err_t burst_read(ds1302_t *dev, uint8_t reg, uint8_t *dst, uint8_t len)
{
    esp_err_t err;

    PORT_ENTER_CRITICAL;
    if ((err = prepare(dev, GPIO_MODE_OUTPUT)) == ESP_OK
            && (err = write_byte(dev, reg | 0x01)) == ESP_OK
            && (err = prepare(dev, GPIO_MODE_INPUT)) == ESP_OK)
    {
        for (uint8_t i = 0; i < len && err == ESP_OK; i++, dst++)
            err = read_byte(dev, dst);
    }
    return end_transaction(dev, err);
}

static esp_err_t burst_write(ds1302_t *dev, uint8_t reg, const uint8_t *src, uint8_t len)
{
    esp_err_t err;

    PORT_ENTER_CRITICAL;
    if ((err = prepare(dev, GPIO_MODE_OUTPUT)) == ESP_OK
            && (err = write_byte(dev, reg)) == ESP_OK)
    {
        for (uint8_t i = 0; i < len && err == ESP_OK; i++, src++)
            err = write_byte(dev, *src);
    }
    return end_transaction(dev, err);
}

static esp_err_t update_register(ds1302_t *dev, uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t r;
    CHECK(read_register(dev, reg, &r));
    return write_register(dev, reg, (r & mask) | val);
}

///////////////////////////////////////////////////////////////////////////////

esp_err_t ds1302_init(ds1302_t *dev)
{
    CHECK_ARG(dev);
    CHECK_ARG(GPIO_IS_VALID_OUTPUT_GPIO(dev->ce_pin)
              && GPIO_IS_VALID_OUTPUT_GPIO(dev->io_pin)
              && GPIO_IS_VALID_OUTPUT_GPIO(dev->sclk_pin));
    /* the chip has one shared data line, two pins on it would drive against
     * each other */
    CHECK_ARG(dev->ce_pin != dev->io_pin
              && dev->ce_pin != dev->sclk_pin
              && dev->io_pin != dev->sclk_pin);

    /* the output latches are set before the pads are switched on: configuring
     * first with a high default level would send a clock edge to a selected
     * chip */
    CHECK(gpio_set_level(dev->ce_pin, 0));
    CHECK(gpio_set_level(dev->sclk_pin, 0));

    gpio_config_t io_conf;
    memset(&io_conf, 0, sizeof(gpio_config_t));
    io_conf.mode = GPIO_MODE_OUTPUT;
    io_conf.pin_bit_mask =
        GPIO_BIT(dev->ce_pin) |
        GPIO_BIT(dev->sclk_pin);
    CHECK(gpio_config(&io_conf));

    /* the data line belongs to the chip between transfers */
    gpio_config_t io_pin_conf;
    memset(&io_pin_conf, 0, sizeof(gpio_config_t));
    io_pin_conf.mode = GPIO_MODE_INPUT;
    io_pin_conf.pin_bit_mask = GPIO_BIT(dev->io_pin);
    CHECK(gpio_config(&io_pin_conf));

    bool r;
    CHECK(ds1302_is_running(dev, &r));
    dev->ch = !r;

    return ESP_OK;
}

esp_err_t ds1302_start(ds1302_t *dev, bool start)
{
    CHECK_ARG(dev);

    CHECK(update_register(dev, CH_REG, CH_MASK, start ? 0 : CH_BIT));
    dev->ch = !start;

    return ESP_OK;
}

esp_err_t ds1302_is_running(ds1302_t *dev, bool *running)
{
    CHECK_ARG(dev && running);

    uint8_t r;
    CHECK(read_register(dev, CH_REG, &r));
    *running = !(r & CH_BIT);
    dev->ch = !*running;

    return ESP_OK;
}

esp_err_t ds1302_set_write_protect(ds1302_t *dev, bool wp)
{
    CHECK_ARG(dev);

    return update_register(dev, WP_REG, WP_MASK, wp ? WP_BIT : 0);
}

esp_err_t ds1302_get_write_protect(ds1302_t *dev, bool *wp)
{
    CHECK_ARG(dev && wp);

    uint8_t r;
    CHECK(read_register(dev, WP_REG, &r));
    *wp = (r & WP_BIT) != 0;

    return ESP_OK;
}

esp_err_t ds1302_get_time(ds1302_t *dev, struct tm *time)
{
    CHECK_ARG(dev && time);

    memset(time, 0, sizeof(struct tm));
    /* the chip has no idea about daylight saving time */
    time->tm_isdst = -1;

    uint8_t buf[7];
    CHECK(burst_read(dev, CLOCK_BURST, buf, 7));

    /* the PB bit is not a BCD digit: in 12-hour mode bit 5 is AM/PM */
    uint8_t hour_mask = (buf[2] & HOUR12_BIT) ? HOUR12_MASK : HOUR24_MASK;

    if (!bcd_valid(buf[0] & SECONDS_MASK) || !bcd_valid(buf[1] & MINUTES_MASK)
            || !bcd_valid(buf[2] & hour_mask) || !bcd_valid(buf[3] & DATE_MASK)
            || !bcd_valid(buf[4] & MONTH_MASK) || !bcd_valid(buf[5] & WEEKDAY_MASK)
            || !bcd_valid(buf[6]))
        return ESP_ERR_INVALID_RESPONSE;

    time->tm_sec = bcd2dec(buf[0] & SECONDS_MASK);
    time->tm_min = bcd2dec(buf[1] & MINUTES_MASK);
    if (buf[2] & HOUR12_BIT)
    {
        /* 12-hour mode stores 12 for midnight and noon, so 12 AM is 0:00 */
        time->tm_hour = bcd2dec(buf[2] & HOUR12_MASK);
        if (time->tm_hour < 1 || time->tm_hour > 12)
            return ESP_ERR_INVALID_RESPONSE;
        if (time->tm_hour == 12)
            time->tm_hour = 0;
        if (buf[2] & PM_BIT)
            time->tm_hour += 12;
    }
    else time->tm_hour = bcd2dec(buf[2] & HOUR24_MASK);
    time->tm_mday = bcd2dec(buf[3] & DATE_MASK);
    time->tm_mon  = bcd2dec(buf[4] & MONTH_MASK) - 1;
    time->tm_wday = bcd2dec(buf[5] & WEEKDAY_MASK) - 1;
    time->tm_year = bcd2dec(buf[6]) + 100;

    /* the chip stores 1..31 for the day, 1..12 for the month and 1..7 for the
     * weekday; anything else means the registers do not hold a time */
    if (time->tm_sec > 59 || time->tm_min > 59 || time->tm_hour > 23
            || time->tm_mday < 1 || time->tm_mday > 31
            || time->tm_mon < 0 || time->tm_mon > 11
            || time->tm_wday < 0 || time->tm_wday > 6
            || time->tm_year > 199)
        return ESP_ERR_INVALID_RESPONSE;

    return ESP_OK;
}

esp_err_t ds1302_set_time(ds1302_t *dev, const struct tm *time)
{
    CHECK_ARG(dev && time);
    CHECK_ARG(time->tm_sec >= 0 && time->tm_sec <= 59
              && time->tm_min >= 0 && time->tm_min <= 59
              && time->tm_hour >= 0 && time->tm_hour <= 23
              && time->tm_mday >= 1 && time->tm_mday <= 31
              && time->tm_mon >= 0 && time->tm_mon <= 11
              && time->tm_wday >= 0 && time->tm_wday <= 6
              && time->tm_year >= 100 && time->tm_year <= 199);

    uint8_t buf[8] =
    {
        dec2bcd(time->tm_sec) | (dev->ch ? CH_BIT : 0),
        dec2bcd(time->tm_min),
        dec2bcd(time->tm_hour),
        dec2bcd(time->tm_mday),
        dec2bcd(time->tm_mon  + 1),
        dec2bcd(time->tm_wday + 1),
        dec2bcd(time->tm_year - 100),
        0
    };
    return burst_write(dev, CLOCK_BURST, buf, 8);
}

esp_err_t ds1302_read_sram(ds1302_t *dev, uint8_t offset, void *buf, uint8_t len)
{
    CHECK_ARG(dev && buf && len);
    CHECK_ARG(offset <= DS1302_RAM_SIZE && len <= DS1302_RAM_SIZE - offset);

    uint8_t *dst = buf;

    /* the burst command always starts at the first RAM byte, so only a read
     * from the beginning can use it; the rest goes register by register */
    if (offset == 0)
        return burst_read(dev, RAM_BURST, dst, len);

    for (uint8_t i = 0; i < len; i++)
        CHECK(read_register(dev, RAM_REG | ((offset + i) << 1), &dst[i]));

    return ESP_OK;
}

esp_err_t ds1302_write_sram(ds1302_t *dev, uint8_t offset, const void *buf, uint8_t len)
{
    CHECK_ARG(dev && buf && len);
    CHECK_ARG(offset <= DS1302_RAM_SIZE && len <= DS1302_RAM_SIZE - offset);

    const uint8_t *src = buf;

    if (offset == 0)
        return burst_write(dev, RAM_BURST, src, len);

    for (uint8_t i = 0; i < len; i++)
        CHECK(write_register(dev, RAM_REG | ((offset + i) << 1), src[i]));

    return ESP_OK;
}
