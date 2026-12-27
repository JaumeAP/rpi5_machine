/*
 * rp1: the /init with which the RP1 tests boot Raspberry Pi OS's kernel, and
 * a mainline one, from a USB drive.
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * It uses the RP1's devices as programs do, through the kernel's drivers:
 * it reports the rates the common clock framework gives the clocks, drives
 * a header pin and waits for edges on another through the GPIO character
 * device, reads and writes an EEPROM on I2C1, a flash on SPI0 and an SD card
 * on SDIO0, reads the ADC, waits for the kernel to turn the fan on, writes a
 * file to the drive, waits for a key of the USB keyboard, exchanges Ethernet
 * frames with the test (net.h) and answers a line typed at UART0. It leaves
 * out what the mainline kernel has no drivers for, reports each step through
 * the kernel log, which reaches the console, and powers off.
 */

#define PROGRAM "rp1"
#include "net.h"

/* include/uapi/linux/gpio.h */
struct gpiochip_info {
    char name[32];
    char label[32];
    u32 lines;
};

struct gpio_v2_line_config {
    u64 flags;
    u32 num_attrs;
    u32 padding[5];
    u64 attrs[10][3];
};

struct gpio_v2_line_request {
    u32 offsets[64];
    char consumer[32];
    struct gpio_v2_line_config config;
    u32 num_lines;
    u32 event_buffer_size;
    u32 padding[5];
    int fd;
};

struct gpio_v2_line_values {
    u64 bits;
    u64 mask;
};

struct gpio_v2_line_event {
    u64 timestamp_ns;
    u32 id;
    u32 offset;
    u32 seqno;
    u32 line_seqno;
    u32 padding[6];
};

#define IOC(dir, nr, type)  ((dir) << 30 | sizeof(type) << 16 | 0xb4 << 8 | (nr))
#define GPIO_GET_CHIPINFO   IOC(2UL, 0x01, struct gpiochip_info)
#define GPIO_GET_LINE       IOC(3UL, 0x07, struct gpio_v2_line_request)
#define GPIO_SET_CONFIG     IOC(3UL, 0x0d, struct gpio_v2_line_config)
#define GPIO_GET_VALUES     IOC(3UL, 0x0e, struct gpio_v2_line_values)
#define GPIO_SET_VALUES     IOC(3UL, 0x0f, struct gpio_v2_line_values)
#define GPIO_INPUT          (1 << 2)
#define GPIO_OUTPUT         (1 << 3)
#define GPIO_EDGE_RISING    (1 << 4)
#define GPIO_EDGE_FALLING   (1 << 5)
#define GPIO_PULL_UP        (1 << 8)
#define GPIO_PULL_DOWN      (1 << 9)
#define GPIO_EVENT_RISING   1
#define GPIO_EVENT_FALLING  2

#define GPIO_LABEL          "pinctrl-rp1"
#define GPIO_LINES          54
#define GPIO_OUT_PIN        17
#define GPIO_IN_PIN         27

/* include/uapi/linux/i2c.h and i2c-dev.h */
struct i2c_msg {
    u16 addr;
    u16 flags;
    u16 len;
    u8 *buf;
};
#define I2C_M_RD            1
struct i2c_rdwr_ioctl_data {
    struct i2c_msg *msgs;
    u32 nmsgs;
};
#define I2C_RDWR            0x0707

#define I2C                 "/dev/i2c-1"
#define EEPROM_ADDR         0x50
#define EEPROM_TEXT         "raspi5b rp1 eeprom, a text longer than the FIFOs"
#define EEPROM_COPY         0x200

/* include/uapi/linux/spi/spidev.h */
struct spi_ioc_transfer {
    u64 tx_buf;
    u64 rx_buf;
    u32 len;
    u32 speed_hz;
    u16 delay_usecs;
    u8 bits_per_word;
    u8 cs_change;
    u8 tx_nbits;
    u8 rx_nbits;
    u8 word_delay_usecs;
    u8 pad;
};
#define SPI_IOC_MESSAGE(n)  \
    (1UL << 30 | (n) * sizeof(struct spi_ioc_transfer) << 16 | 'k' << 8)

#define SPI                 "/dev/spidev0.0"
#define SPI_CONTROLLER      "/sys/class/spi_master/spi0"
#define FLASH_ID            "\xef\x40\x14"
#define FLASH_READ_ID       0x9f
#define FLASH_WRITE_ENABLE  0x06
#define FLASH_PROGRAM       0x02
#define FLASH_READ          0x03
#define FLASH_PAGE          256

/* In sysfs, a hwmon device's directory: the digit is its number */
#define HWMON               "/sys/class/hwmon/hwmon0/"
#define HWMON_DIGIT         (sizeof(HWMON) - 3)
/* The fan's speed the device tree gives for 60 to 67.5 degrees C, of 255 */
#define FAN_SPEED           "125\n"

/* The card's first sector has the text, and the second is to have a copy */
#define SD_TEXT             "raspi5b rp1 card"
#define SD_SECTOR           512

#define UART                "/dev/ttyAMA0"
#define PING                "raspi5b rp1 ping"

struct pollfd {
    int fd;
    u16 events;
    u16 revents;
};
#define POLLIN              1

static const char *const modules[] = {
    "/lib/modules/i2c-designware-core.ko",
    "/lib/modules/i2c-designware-platform.ko",
    "/lib/modules/i2c-dev.ko",
    "/lib/modules/spi-dw.ko",
    "/lib/modules/spi-dw-mmio.ko",
    "/lib/modules/spidev.ko",
    "/lib/modules/rp1-adc.ko",
    "/lib/modules/pwm-fan.ko",
    "/lib/modules/sdhci-of-dwcmshc.ko",
};

static const char *const clocks[] = {
    "pll_sys_core", "pll_audio_core", "pll_sys", "pll_sys_sec", "clk_sys",
    "clk_eth", "clk_eth_tsu", "clk_uart", "clk_sdio_timer",
};

/* What each clock's file in debugfs says, as "rp1: <clock> <rate>" */
static void report_clocks(void)
{
    static char path[128], text[32], line[64];

    mount("debugfs", "/debug", "debugfs");
    for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++) {
        const char *parts[] = { "/debug/clk/", clocks[i], "/clk_rate" };
        u64 n = 0;

        for (unsigned p = 0; p < 3; p++) {
            memcpy(path + n, parts[p], length(parts[p]));
            n += length(parts[p]);
        }
        path[n] = 0;
        read_file(path, text, sizeof(text));
        text[length(text) - 1] = 0;
        n = length(clocks[i]);
        memcpy(line, clocks[i], n);
        line[n] = ' ';
        line[n + 1] = 0;
        say(line, text);
    }
}

static int gpio_chip(void)
{
    static char path[] = "/dev/gpiochip0";
    struct gpiochip_info info;

    for (char c = '0'; c <= '9'; c++) {
        int fd;

        path[sizeof(path) - 2] = c;
        fd = open_file(path, O_RDWR);
        if (fd < 0) {
            continue;
        }
        if (!syscall(SYS_ioctl, fd, GPIO_GET_CHIPINFO, &info, 0) &&
            starts_with(info.label, GPIO_LABEL) && info.lines == GPIO_LINES) {
            return fd;
        }
        syscall(SYS_close, fd, 0, 0, 0);
    }
    fail(GPIO_LABEL);
    return -1;
}

static int gpio_line(int chip, u32 pin, u64 flags)
{
    static struct gpio_v2_line_request req;

    memset(&req, 0, sizeof(req));
    req.offsets[0] = pin;
    memcpy(req.consumer, PROGRAM, sizeof(PROGRAM));
    req.config.flags = flags;
    req.num_lines = 1;
    if (syscall(SYS_ioctl, chip, GPIO_GET_LINE, &req, 0)) {
        fail("GPIO line request");
    }
    return req.fd;
}

static void gpio_expect(int line, u64 value)
{
    struct gpio_v2_line_values v = { 0, 1 };

    if (syscall(SYS_ioctl, line, GPIO_GET_VALUES, &v, 0) || v.bits != value) {
        fail("GPIO value");
    }
}

/* Change the pin's pull, and wait for the edge that makes */
static void gpio_edge(int line, u64 pull, u32 event)
{
    static struct gpio_v2_line_config config;
    struct { s64 sec, nsec; } timeout = { 5, 0 };
    struct pollfd pfd = { line, POLLIN, 0 };
    struct gpio_v2_line_event ev;

    config.flags = GPIO_INPUT | GPIO_EDGE_RISING | GPIO_EDGE_FALLING | pull;
    if (syscall(SYS_ioctl, line, GPIO_SET_CONFIG, &config, 0)) {
        fail("GPIO pull");
    }
    if (syscall(SYS_ppoll, &pfd, 1, &timeout, 0) != 1 ||
        syscall(SYS_read, line, &ev, sizeof(ev), 0) != sizeof(ev) ||
        ev.id != event || ev.offset != GPIO_IN_PIN) {
        fail("GPIO edge");
    }
}

/*
 * Mainline's pinctrl-rp1 (v7.4) writes 1 to the RIO's CLR alias with
 * regmap_field_write(), which reads the alias first and leaves out a write
 * that changes nothing. By the datasheet's section 2.4 the alias reads as the
 * register, so a line that is high is never driven low again: with that
 * kernel, only go from low to high.
 */
static void check_gpio(int vendor_kernel)
{
    int chip = gpio_chip(), out, in;
    u64 values = vendor_kernel ? 4 : 2;

    out = gpio_line(chip, GPIO_OUT_PIN, GPIO_OUTPUT);
    for (u64 value = 0; value < values; value++) {
        struct gpio_v2_line_values v = { value & 1, 1 };

        if (syscall(SYS_ioctl, out, GPIO_SET_VALUES, &v, 0)) {
            fail("GPIO output");
        }
        gpio_expect(out, value & 1);
    }
    say("GPIO output works", "");

    in = gpio_line(chip, GPIO_IN_PIN, GPIO_INPUT | GPIO_EDGE_RISING |
                   GPIO_EDGE_FALLING | GPIO_PULL_DOWN);
    gpio_expect(in, 0);
    gpio_edge(in, GPIO_PULL_UP, GPIO_EVENT_RISING);
    gpio_expect(in, 1);
    gpio_edge(in, GPIO_PULL_DOWN, GPIO_EVENT_FALLING);
    say("GPIO interrupts work", "");
}

static void i2c_transfer(struct i2c_msg *msgs, u32 n)
{
    struct i2c_rdwr_ioctl_data data = { msgs, n };
    int fd = open_file(I2C, O_RDWR);

    if (fd < 0 || syscall(SYS_ioctl, fd, I2C_RDWR, &data, 0) != n) {
        fail(I2C);
    }
    syscall(SYS_close, fd, 0, 0, 0);
}

/* The text the test left at 0 of the 4 KiB EEPROM, copied to EEPROM_COPY */
static void check_i2c(void)
{
    static u8 buf[2 + sizeof(EEPROM_TEXT)];
    struct i2c_msg msgs[] = {
        { EEPROM_ADDR, 0, 2, buf },
        { EEPROM_ADDR, I2C_M_RD, sizeof(EEPROM_TEXT), buf + 2 },
    };

    i2c_transfer(msgs, 2);
    if (!starts_with((char *)buf + 2, EEPROM_TEXT)) {
        fail("EEPROM");
    }
    buf[0] = EEPROM_COPY >> 8;
    buf[1] = EEPROM_COPY & 0xff;
    msgs[0].len = sizeof(buf);
    i2c_transfer(msgs, 1);
    say("the EEPROM works", "");
}

/* Send a command to the flash, and then send or receive the rest */
static void spi_command(int fd, const u8 *command, u32 length, const u8 *tx,
                        u8 *rx, u32 n)
{
    struct spi_ioc_transfer xfers[2];
    u32 messages = n ? 2 : 1;

    memset(xfers, 0, sizeof(xfers));
    xfers[0].tx_buf = (u64)command;
    xfers[0].len = length;
    xfers[1].tx_buf = (u64)tx;
    xfers[1].rx_buf = (u64)rx;
    xfers[1].len = n;
    if (syscall(SYS_ioctl, fd, SPI_IOC_MESSAGE(messages), xfers, 0) < 0) {
        fail(SPI);
    }
}

/* The flash's identifier, and its first page, which the test left erased */
static void check_spi(void)
{
    static const u8 read_id = FLASH_READ_ID, enable = FLASH_WRITE_ENABLE;
    static const u8 program[4] = { FLASH_PROGRAM }, read[4] = { FLASH_READ };
    static u8 id[4], page[FLASH_PAGE], buf[FLASH_PAGE];
    int fd = open_file(SPI, O_RDWR);

    if (fd < 0) {
        fail(SPI);
    }
    spi_command(fd, &read_id, 1, 0, id, 3);
    if (!starts_with((char *)id, FLASH_ID)) {
        fail("flash identifier");
    }
    for (u32 i = 0; i < FLASH_PAGE; i++) {
        page[i] = (u8)i;
    }
    spi_command(fd, &enable, 1, 0, 0, 0);
    spi_command(fd, program, 4, page, 0, FLASH_PAGE);
    spi_command(fd, read, 4, 0, buf, FLASH_PAGE);
    for (u32 i = 0; i < FLASH_PAGE; i++) {
        if (buf[i] != page[i]) {
            fail("flash contents");
        }
    }
    syscall(SYS_close, fd, 0, 0, 0);
    say("the flash works", "");
}

/* Copy @from to @to, and return the end of the copy */
static char *copy(char *to, const char *from)
{
    while ((*to = *from++)) {
        to++;
    }
    return to;
}

/* Put the path of @file of the hwmon device called @name, a line, in @path */
static void find_hwmon(const char *name, const char *file, char *path)
{
    static char buf[64];
    int fd;

    for (char digit = '0'; digit <= '9'; digit++) {
        copy(copy(path, HWMON), "name");
        path[HWMON_DIGIT] = digit;
        fd = open_file(path, O_RDONLY);
        if (fd < 0) {
            continue;
        }
        syscall(SYS_close, fd, 0, 0, 0);
        read_file(path, buf, sizeof(buf));
        if (starts_with(buf, name)) {
            copy(path + sizeof(HWMON) - 1, file);
            return;
        }
    }
    fail(name);
}

/* The chip's temperature and the voltages of the first and last input */
static void check_adc(void)
{
    static const char *const files[] = {
        "temp1_input", "in1_input", "in4_input",
    };
    static char path[64], buf[32], message[64];

    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        find_hwmon("rp1_adc\n", files[i], path);
        read_file(path, buf, sizeof(buf));
        copy(copy(copy(message, files[i]), " "), buf);
        say(message, "");
    }
}

/* At the SoC's temperature, which the test sets, the kernel runs the fan */
static void check_fan(void)
{
    static char path[64], buf[32];

    find_hwmon("pwmfan\n", "pwm1", path);
    for (int i = 0; i < 100; i++) {
        read_file(path, buf, sizeof(buf));
        if (starts_with(buf, FAN_SPEED)) {
            say("the fan runs", "");
            return;
        }
        sleep_ms(100);
    }
    fail(path);
}

static void check_sd(void)
{
    static u8 sector[SD_SECTOR], copied[SD_SECTOR];
    static char path[] = "/dev/mmcblk0";
    int fd = -1;

    /* The kernel looks for a card in the background */
    for (int i = 0; fd < 0 && i < 100; i++) {
        for (char digit = '0'; fd < 0 && digit <= '9'; digit++) {
            path[sizeof(path) - 2] = digit;
            fd = open_file(path, O_RDWR);
        }
        if (fd < 0) {
            sleep_ms(100);
        }
    }
    if (fd < 0) {
        fail("no SD card");
    }
    if (syscall(SYS_pread64, fd, sector, SD_SECTOR, 0) != SD_SECTOR ||
        !starts_with((char *)sector, SD_TEXT)) {
        fail("SD card read");
    }
    if (syscall(SYS_pwrite64, fd, sector, SD_SECTOR, SD_SECTOR) != SD_SECTOR ||
        syscall(SYS_fsync, fd, 0, 0, 0) ||
        syscall(SYS_pread64, fd, copied, SD_SECTOR, SD_SECTOR) != SD_SECTOR ||
        !starts_with((char *)copied, SD_TEXT)) {
        fail("SD card write");
    }
    syscall(SYS_close, fd, 0, 0, 0);
    say("the SD card works at ", path);
}

/* The root file system is on the USB drive, where the test left the file */
static void check_usb_drive(void)
{
    write_file("/written", "raspi5b rp1 wrote this\n");
    syscall(SYS_sync, 0, 0, 0, 0);
    say("wrote to the USB drive", "");
}

/* include/uapi/linux/input.h */
struct input_event {
    s64 sec, usec;
    u16 type;
    u16 code;
    u32 value;
};
#define EV_KEY              1
#define KEY_A               30

/* The test presses A, on the only device that has keys to press */
static void check_usb_keyboard(void)
{
    static char path[] = "/dev/input/event0";
    struct { s64 sec, nsec; } timeout = { 30, 0 };
    struct pollfd pfds[8];
    int n = 0;

    for (char c = '0'; c < '8'; c++) {
        path[sizeof(path) - 2] = c;
        pfds[n].fd = open_file(path, O_RDONLY);
        pfds[n].events = POLLIN;
        n += pfds[n].fd >= 0;
    }
    if (!n) {
        fail("no input device");
    }
    say("waiting for a key", "");
    while (syscall(SYS_ppoll, pfds, n, &timeout, 0) > 0) {
        for (int i = 0; i < n; i++) {
            struct input_event ev;

            if ((pfds[i].revents & POLLIN) &&
                syscall(SYS_read, pfds[i].fd, &ev, sizeof(ev), 0) ==
                sizeof(ev) &&
                ev.type == EV_KEY && ev.code == KEY_A && ev.value == 1) {
                say("the USB keyboard works", "");
                return;
            }
        }
    }
    fail("no key");
}

/* Ask for a line at UART0, whose terminal is in its default, cooked mode */
static void check_uart(void)
{
    static char line[128];
    int fd = open_file(UART, O_RDWR);
    s64 n;

    if (fd < 0) {
        fail(UART);
    }
    say("waiting for a line at " UART, "");
    n = syscall(SYS_read, fd, line, sizeof(line) - 1, 0);
    if (n != sizeof(PING) || !starts_with(line, PING)) {
        fail("line from " UART);
    }
    syscall(SYS_write, fd, "raspi5b rp1 pong\n", 17, 0);
    syscall(SYS_close, fd, 0, 0, 0);
}

void init_main(void)
{
    /*
     * Raspberry Pi OS's kernel comes with modules. The mainline one has its
     * drivers built in, and none for the ADC, the fan's PWM and SDIO. It
     * finds the SPI controller, but spidev wants a device it knows in the
     * tree. It has a driver for the UARTs, but cannot add them: an AMBA
     * device's registers must not lie in a resource that is taken, as the
     * PCI device's BAR is.
     */
    int vendor_kernel = open_file("/lib/modules", O_RDONLY) >= 0;

    open_log();
    mount("sysfs", "/sys", "sysfs");
    report_clocks();
    check_gpio(vendor_kernel);
    if (vendor_kernel) {
        for (unsigned m = 0; m < sizeof(modules) / sizeof(modules[0]); m++) {
            load_module(modules[m]);
        }
        check_spi();
        check_adc();
        check_fan();
        check_sd();
    } else if (open_file(SPI_CONTROLLER, O_RDONLY) < 0) {
        fail(SPI_CONTROLLER);
    }
    check_i2c();
    check_usb_drive();
    check_usb_keyboard();
    net_ping("macb");
    if (vendor_kernel) {
        check_uart();
    }
    say("powering off", "");
    power(REBOOT_POWER_OFF);
}
