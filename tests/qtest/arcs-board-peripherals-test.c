/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Exercise individual board devices through the ARCS controllers. */
#include "qemu/osdep.h"
#include "listenai-test-utils.h"

#define MUX   0x47500000
#define GPIO  0x46700000
#define SPI   0x47000000
#define I2C   0x46d00000
#define DVP   0x45000800
#define DMA   0x45900000
#define RAM   0x20012000

static void setup_i2c(QTestState *q, uint8_t address)
{
    /* I2C0 on PB7/PB6, independently of the GPIO control pins. */
    qtest_writel(q, MUX + 39 * 4, 8);
    qtest_writel(q, MUX + 38 * 4, 8);
    qtest_writel(q, I2C + 0x2c, 5 | (20 << 4));
    qtest_writel(q, I2C + 0x1c, address);
}

static unsigned i2c_command(QTestState *q, unsigned command)
{
    qtest_writel(q, I2C + 0x18, 0x3f8);
    qtest_writel(q, I2C + 0x24, command);
    qtest_writel(q, I2C + 0x28, 1);
    qtest_clock_step(q, 500000);
    unsigned status = qtest_readl(q, I2C + 0x18);
    g_assert_cmphex(status & 0x200, ==, 0x200);
    return status;
}

static bool send_bytes(QTestState *q, const uint8_t *data, size_t n, bool stop)
{
    qtest_writel(q, I2C + 0x28, 5);
    for (size_t i = 0; i < n; i++) {
        qtest_writel(q, I2C + 0x20, data[i]);
    }
    return i2c_command(q, 0x1c00 | (stop ? 0x200 : 0) | n) & 0x400;
}

static uint8_t read_byte(QTestState *q)
{
    g_assert_cmphex(i2c_command(q, 0x1f01) & 8, ==, 8);
    return qtest_readl(q, I2C + 0x20);
}

static void test_bl6138_flash_reset(void)
{
    const uint8_t loader[] = { 0x0a, 0xf5, 0xe7, 0xe8 };
    const uint8_t program[] = { 0x0f, 0xf0, 0, 9, 0, 9, 0x5a };
    const uint8_t read_flash[] = { 0x0d, 0xf2, 0, 9, 0, 9 };
    const uint8_t erase[] = { 0x09, 0xf6 };
    const uint8_t invalid[] = { 0x0d, 0xf2, 0, 9, 0, 8 };
    QTestState *q = listenai_test_arcs_board(
        "\"touch\":{\"model\":\"bl6138\",\"SCL\":39,\"SDA\":38,"
        "\"RESET\":2,\"INT\":3}");
    setup_i2c(q, 0x2c);
    qtest_writel(q, GPIO + 0x30, 1 << 2);
    qtest_writel(q, GPIO + 0x28, (1 << 2) | (1 << 3));
    qtest_clock_step(q, 120000000);
    g_assert_true(send_bytes(q, loader, sizeof(loader), true));
    qtest_clock_step(q, 50000000);
    g_assert_false(send_bytes(q, invalid, sizeof(invalid), true));
    g_assert_true(send_bytes(q, program, sizeof(program), true));
    qtest_clock_step(q, 5000000);
    g_assert_true(send_bytes(q, read_flash, sizeof(read_flash), false));
    g_assert_cmphex(read_byte(q), ==, 0x5a);

    /* Reset while erase is busy, then read the same programmed byte. */
    g_assert_true(send_bytes(q, erase, sizeof(erase), true));
    g_assert_false(send_bytes(q, read_flash, sizeof(read_flash), false));
    qtest_writel(q, GPIO + 0x2c, 1 << 2);
    qtest_clock_step(q, 50000000);
    qtest_writel(q, GPIO + 0x30, 1 << 2);
    qtest_clock_step(q, 120000000);
    g_assert_true(send_bytes(q, loader, sizeof(loader), true));
    qtest_clock_step(q, 50000000);
    g_assert_true(send_bytes(q, read_flash, sizeof(read_flash), false));
    g_assert_cmphex(read_byte(q), ==, 0x5a);

    /* The same erase completes when reset is left deasserted. */
    g_assert_true(send_bytes(q, erase, sizeof(erase), true));
    qtest_clock_step(q, 50000000);
    g_assert_true(send_bytes(q, read_flash, sizeof(read_flash), false));
    g_assert_cmphex(read_byte(q), ==, 0xff);
    qtest_quit(q);
}

static void ov2659_write(QTestState *q, uint16_t reg, uint8_t value)
{
    const uint8_t data[] = { reg >> 8, reg, value };
    g_assert_true(send_bytes(q, data, sizeof(data), true));
}

static void arm_line(QTestState *q)
{
    qtest_writel(q, DVP, 16);
    qtest_writel(q, DVP + 4, 1);
    qtest_writel(q, DVP + 0x2c, 0x7ff);
    qtest_writel(q, DMA + 0x154, 0xfff);
    qtest_writel(q, DMA + 0x54, 0x45001000);
    qtest_writel(q, DMA + 0x5c, RAM);
    qtest_writel(q, DMA + 0x270, 2);
    qtest_writel(q, DMA + 0x2c, 8);
    qtest_writel(q, DMA + 0x28, 17);
    qtest_writel(q, DMA, 0x5000c283);
    qtest_writel(q, DVP + 0x20, 1);
}

static void test_ov2659_dvp(void)
{
    QTestState *q = listenai_test_arcs_board(
        "\"camera\":{\"model\":\"ov2659\",\"pwdn_strap\":false,"
        "\"pads\":{\"SCL\":39,\"SDA\":38,\"RESET\":4,\"MCLK\":26,"
        "\"PCLK\":12,\"HSYNC\":10,\"VSYNC\":11,\"D0\":13,\"D1\":14,"
        "\"D2\":15,\"D3\":16,\"D4\":17,\"D5\":18,\"D6\":19,\"D7\":20}}");
    /* Select binned 400x300 YUYV and the sensor's digital color bars. */
    static const struct { uint16_t reg; uint8_t value; } mode[] = {
        { 0x3000, 3 }, { 0x3001, 0xfc }, { 0x3002, 0xe0 },
        { 0x3004, 0x20 }, { 0x3005, 40 }, { 0x3807, 0xb7 },
        { 0x3808, 1 }, { 0x3809, 0x90 }, { 0x380a, 1 }, { 0x380b, 0x2c },
        { 0x380c, 5 }, { 0x380d, 0x14 }, { 0x380e, 2 }, { 0x380f, 0x68 },
        { 0x3811, 8 }, { 0x3813, 2 }, { 0x3814, 0x31 }, { 0x3815, 0x31 },
        { 0x3820, 0x81 }, { 0x3821, 1 }, { 0x4300, 0x30 }, { 0x4702, 2 },
        { 0x5002, 0x10 }, { 0x50a0, 0x80 }, { 0x0100, 1 },
    };
    const uint8_t chip_id[] = { 0x30, 0x0a };
    const uint8_t write_id[] = { 0x30, 0x0a, 0 };
    const uint8_t stream[] = { 1, 0 };
    const uint32_t sentinel = 0xa5a5a5a5;

    qtest_writel(q, 0x45800008, 0x208000);
    setup_i2c(q, 0x30);
    qtest_writel(q, GPIO + 0x30, 1 << 4);
    qtest_writel(q, GPIO + 0x28, 1 << 4);
    qtest_writel(q, MUX + 26 * 4, 16);
    for (unsigned i = 10; i <= 20; i++) {
        qtest_writel(q, MUX + i * 4, 16);
    }
    qtest_writel(q, 0x4580001c, 2);
    qtest_writel(q, DVP + 0x18, 11);
    qtest_writel(q, DVP + 0x10, 3);
    qtest_writel(q, DVP + 0x14, 1);
    qtest_writel(q, DVP + 0x24, 8);
    qtest_writel(q, DVP + 0x28, 0x13f);
    g_assert_false(send_bytes(q, write_id, sizeof(write_id), true));
    g_assert_true(send_bytes(q, chip_id, sizeof(chip_id), false));
    g_assert_cmphex(read_byte(q), ==, 0x26);
    for (size_t i = 0; i < ARRAY_SIZE(mode); i++) {
        ov2659_write(q, mode[i].reg, mode[i].value);
    }
    qtest_writel(q, RAM + 32, sentinel);
    arm_line(q);
    qtest_clock_step(q, 2000000);
    g_assert_cmphex(qtest_readl(q, DMA + 0x158) & 1, ==, 1);
    for (unsigned i = 0; i < 8; i++) {
        g_assert_cmphex(qtest_readl(q, RAM + i * 4), ==, 0x80ff80ff);
    }
    g_assert_cmphex(qtest_readl(q, RAM + 32), ==, sentinel);

    qtest_writel(q, DVP + 0x20, 0);
    qtest_writel(q, RAM, sentinel);
    arm_line(q);
    qtest_clock_step(q, 1);
    g_assert_cmphex(qtest_readl(q, DVP + 0x38) & 0x80, ==, 0x80);
    qtest_writel(q, GPIO + 0x2c, 1 << 4);
    qtest_clock_step(q, 2000000);
    g_assert_cmphex(qtest_readl(q, DMA + 0x158) & 1, ==, 0);
    g_assert_cmphex(qtest_readl(q, RAM), ==, sentinel);
    qtest_writel(q, GPIO + 0x30, 1 << 4);
    g_assert_true(send_bytes(q, stream, sizeof(stream), false));
    g_assert_cmphex(read_byte(q), ==, 0);
    qtest_quit(q);
}

static QTestState *start_jd9853(void)
{
    QTestState *q = listenai_test_arcs_board(
        "\"panel\":{\"model\":\"jd9853\",\"pads\":{\"SCK\":25,\"SDI\":24,"
        "\"CS\":22,\"DC\":3,\"RESET\":4},\"width\":8,\"height\":8,"
        "\"x_offset\":0,\"y_offset\":0,\"rotation\":0,\"inverted\":false,"
        "\"backlight_pad\":5,\"backlight_active\":1}");
    const uint32_t control = (1 << 4) | (1 << 5);

    qtest_writel(q, MUX + 22 * 4, 5);
    qtest_writel(q, MUX + 24 * 4, 5);
    qtest_writel(q, MUX + 25 * 4, 5);
    qtest_writel(q, GPIO + 0x30, control);
    qtest_writel(q, GPIO + 0x28, control | (1 << 3));
    qtest_clock_step(q, 120000000);
    qtest_writel(q, 0x46000014, 0x13801008);
    qtest_writel(q, SPI + 0x38, 16); /* Enable end-of-transfer status. */
    qtest_writel(q, SPI + 0x40, 255);
    qtest_writel(q, SPI + 0x10, 0x703); /* 8-bit, mode 3, 1 us per byte */
    qtest_writel(q, SPI + 0x20, 0x01000000);
    return q;
}

static void lcd_transfer(QTestState *q, bool data, const uint8_t *bytes,
                         size_t size)
{
    qtest_writel(q, GPIO + (data ? 0x30 : 0x2c), 1 << 3);
    qtest_writel(q, SPI + 0x18, size - 1);
    qtest_writel(q, SPI + 0x3c, 16);
    for (size_t i = 0; i < size; i++) {
        qtest_writel(q, SPI + 0x2c, bytes[i]);
    }
    qtest_writel(q, SPI + 0x24, 0);
    qtest_clock_step(q, 1000 * size);
    g_assert_cmphex(qtest_readl(q, SPI + 0x3c) & 16, ==, 16);
}

static void lcd_command(QTestState *q, uint8_t op, const uint8_t *bytes,
                        size_t size)
{
    lcd_transfer(q, false, &op, 1);
    if (size) {
        lcd_transfer(q, true, bytes, size);
    }
}

static void assert_first_pixel(QTestState *q, const uint8_t rgb[3])
{
    static const char header[] = "P6\n8 8\n255\n";
    g_autofree char *path = NULL;
    g_autofree char *ppm = NULL;
    size_t size;
    int fd = g_file_open_tmp("jd9853-scanout-XXXXXX", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    qtest_clock_step(q, 40000000);
    qtest_qmp_assert_success(q, "{'execute':'screendump','arguments':"
                             "{'filename':%s,'format':'ppm'}}", path);
    g_assert_true(g_file_get_contents(path, &ppm, &size, NULL));
    unlink(path);
    g_assert_cmpuint(size, ==, sizeof(header) - 1 + 8 * 8 * 3);
    g_assert_cmpmem(ppm, sizeof(header) - 1, header, sizeof(header) - 1);
    g_assert_cmpmem(ppm + sizeof(header) - 1, 3, rgb, 3);
}

static void test_jd9853_scanout(void)
{
    QTestState *q = start_jd9853();
    const uint8_t unlock[] = { 0x98, 0x53 };
    const uint8_t page = 1, drive[] = { 0x72, 0x12 }, format = 0x55;
    const uint8_t pixel[] = { 0xf8, 0 };
    const uint8_t red[] = { 255, 0, 0 }, black[] = { 0, 0, 0 };

    lcd_command(q, 0xdf, unlock, sizeof(unlock));
    lcd_command(q, 0xde, &page, 1);
    lcd_command(q, 0xc4, drive, sizeof(drive));
    lcd_command(q, 0x11, NULL, 0);
    qtest_clock_step(q, 5000000);
    lcd_command(q, 0x29, NULL, 0);
    lcd_command(q, 0x3a, &format, 1);
    lcd_command(q, 0x2c, pixel, sizeof(pixel));
    assert_first_pixel(q, red);
    qtest_writel(q, GPIO + 0x2c, 1 << 4);
    assert_first_pixel(q, black);
    qtest_quit(q);
}

static void test_jd9853_locked_page(void)
{
    if (g_test_subprocess()) {
        QTestState *q = start_jd9853();

        qtest_set_expected_status(q, 1);
        lcd_command(q, 0xde, NULL, 0);
        qtest_quit(q);
        return;
    }
    g_test_trap_subprocess(NULL, 10 * G_USEC_PER_SEC, 0);
    g_test_trap_assert_failed();
    g_test_trap_assert_stderr("*JD9853 unsupported vendor page or command*");
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("arcs/bl6138/flash-reset", test_bl6138_flash_reset);
    qtest_add_func("arcs/ov2659/dvp-dma-reset", test_ov2659_dvp);
    qtest_add_func("arcs/jd9853/scanout-reset", test_jd9853_scanout);
    qtest_add_func("arcs/jd9853/locked-page", test_jd9853_locked_page);
    return g_test_run();
}
