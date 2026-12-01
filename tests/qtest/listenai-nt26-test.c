/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Exercise the NT26 through the LS26 MUSB host's MMIO and USB transport. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "qobject/qdict.h"
#include "qobject/qjson.h"
#include "listenai-test-utils.h"

#define MUSB        0x41000000
#define FADDR       (MUSB + 0x00)
#define POWER       (MUSB + 0x01)
#define INTRTX      (MUSB + 0x02)
#define INTRRX      (MUSB + 0x04)
#define INTRTXE     (MUSB + 0x06)
#define INTRRXE     (MUSB + 0x08)
#define INTRUSB     (MUSB + 0x0a)
#define INTRUSBE    (MUSB + 0x0b)
#define FIFO(ep)    (MUSB + 0x20 + 4 * (ep))
#define DEVCTL      (MUSB + 0x60)
#define CSR0        (MUSB + 0x102)
#define COUNT0      (MUSB + 0x108)
/* Local endpoints 1 (OUT) and 2 (IN) are routed by TXTYPE/RXTYPE. */
#define TXMAXP      (MUSB + 0x110)
#define TXCSR       (MUSB + 0x112)
#define TXTYPE      (MUSB + 0x11a)
#define RXMAXP      (MUSB + 0x124)
#define RXCSR       (MUSB + 0x126)
#define RXCOUNT     (MUSB + 0x128)
#define RXTYPE      (MUSB + 0x12c)
#define DMA_INTR    (MUSB + 0x200)
#define DMA_CONTROL (MUSB + 0x204)
#define DMA_ADDR    (MUSB + 0x208)
#define DMA_COUNT   (MUSB + 0x20c)
#define DMA_BUFFER  0x20050000
#define USB_IRQ_IP  (0xe0021000 + 4 * 24) /* ECLIC INTIP for MUSB */
#define MICROFRAME  125000
#define BULK_AT     0x63
#define BULK_ECM    0x62
#define HS_PACKET   512

static char *network_library;

static void fifo_write(QTestState *q, unsigned ep, const uint8_t *data,
                       size_t len)
{
    while (len >= 4) {
        qtest_writel(q, FIFO(ep), ldl_le_p(data));
        data += 4;
        len -= 4;
    }
    while (len--) {
        qtest_writeb(q, FIFO(ep), *data++);
    }
}

static void fifo_read(QTestState *q, unsigned ep, uint8_t *data, size_t len)
{
    while (len >= 4) {
        stl_le_p(data, qtest_readl(q, FIFO(ep)));
        data += 4;
        len -= 4;
    }
    while (len--) {
        *data++ = qtest_readb(q, FIFO(ep));
    }
}

static void control_stage(QTestState *q, uint8_t request, uint8_t result)
{
    qtest_writeb(q, CSR0, request);
    qtest_clock_step(q, MICROFRAME);
    g_assert_cmphex(qtest_readw(q, INTRTX), ==, 1);
    g_assert_cmphex(qtest_readb(q, CSR0), ==, result);
}

static void control(QTestState *q, uint8_t type, uint8_t req, uint16_t value,
                    uint16_t index, uint8_t *data, uint16_t len)
{
    uint8_t setup[8] = {type, req};
    unsigned received = 0;

    stw_le_p(setup + 2, value);
    stw_le_p(setup + 4, index);
    stw_le_p(setup + 6, len);
    fifo_write(q, 0, setup, sizeof(setup));
    control_stage(q, 0x0a, 0); /* SETUPPKT | TXPKTRDY */
    while (received < len) {
        control_stage(q, 0x20, 1); /* REQPKT -> RXPKTRDY */
        unsigned count = qtest_readw(q, COUNT0);
        g_assert_cmpuint(count, >, 0);
        g_assert_cmpuint(count, <=, MIN(64, len - received));
        fifo_read(q, 0, data + received, count);
        received += count;
        qtest_writeb(q, CSR0, 0);
    }
    control_stage(q, (type & 0x80) ? 0x42 : 0x60, (type & 0x80) ? 0 : 1);
    qtest_writeb(q, CSR0, 0);
}

static void enumerate(QTestState *q)
{
    uint8_t device[18], config[9], current;

    qtest_writeb(q, POWER, 0x28);
    qtest_clock_step(q, 20000000);
    qtest_writeb(q, POWER, 0x20);
    control(q, 0x80, 6, 0x100, 0, device, sizeof(device));
    g_assert_cmphex(lduw_le_p(device + 8), ==, 0x3505);
    g_assert_cmphex(lduw_le_p(device + 10), ==, 3);
    control(q, 0, 5, 2, 0, NULL, 0); /* SET_ADDRESS */
    qtest_writeb(q, FADDR, 2);
    control(q, 0x80, 6, 0x200, 0, config, sizeof(config));
    g_assert_cmpuint(config[4], ==, 4);
    control(q, 0, 9, 1, 0, NULL, 0); /* SET_CONFIGURATION */
    control(q, 0x80, 8, 0, 0, &current, 1); /* GET_CONFIGURATION */
    g_assert_cmpuint(current, ==, 1);
    control(q, 1, 11, 1, 1, NULL, 0); /* SET_INTERFACE: ECM data */
    control(q, 0x21, 0x43, 0x0e, 0, NULL, 0); /* Ethernet packet filter */
}

static QTestState *start(void)
{
    QTestState *q = listenai_test_arcs_board(
        "\"modem\":{\"id\":\"modem\",\"model\":\"lierda-nt26k0b1\",\"usb\":0,"
        "\"pwrkey_inverted\":true,\"PWRKEY\":33,\"DTR\":32,\"RI\":34}");

    qtest_writeb(q, POWER, 0x20);
    qtest_writeb(q, DEVCTL, 1);
    /* Synthetic wiring. AON forces PB1 high to assert inverted PWRKEY. */
    qtest_writel(q, 0x48100004, 0x01c00002);
    qtest_clock_step(q, 999000000);
    g_assert_cmphex(qtest_readb(q, INTRUSB) & 0x10, ==, 0);
    qtest_clock_step(q, 1000000);
    g_assert_cmphex(qtest_readb(q, INTRUSB) & 0x10, ==, 0x10);
    enumerate(q);
    return q;
}

static void send_packet(QTestState *q, unsigned type, const uint8_t *data,
                        size_t len)
{
    qtest_writew(q, TXMAXP, HS_PACKET);
    qtest_writeb(q, TXTYPE, type);
    fifo_write(q, 1, data, len);
    qtest_writeb(q, TXCSR, 1);
    qtest_clock_step(q, MICROFRAME);
    g_assert_cmphex(qtest_readw(q, INTRTX), ==, 2);
    g_assert_cmphex(qtest_readb(q, TXCSR), ==, 0);
}

static void receive_request(QTestState *q, unsigned type)
{
    qtest_writew(q, RXMAXP, HS_PACKET);
    qtest_writeb(q, RXTYPE, type);
    qtest_writeb(q, RXCSR, 0x20);
}

static unsigned read_packet(QTestState *q, uint8_t *data, size_t size)
{
    unsigned count;

    g_assert_cmphex(qtest_readw(q, INTRRX), ==, 4);
    g_assert_cmphex(qtest_readb(q, RXCSR), ==, 1);
    count = qtest_readw(q, RXCOUNT);
    g_assert_cmpuint(count, <=, size);
    fifo_read(q, 2, data, count);
    qtest_writeb(q, RXCSR, 0);
    return count;
}

static void expect_reply(QTestState *q, const char *expected)
{
    uint8_t data[HS_PACKET];
    unsigned count = read_packet(q, data, sizeof(data));
    g_assert_cmpmem(data, count, expected, strlen(expected));
}

static void assert_nak(QTestState *q)
{
    qtest_clock_step(q, 3 * MICROFRAME);
    g_assert_cmphex(qtest_readb(q, RXCSR), ==, 0x20);
    g_assert_cmphex(qtest_readw(q, INTRRX), ==, 0);
}

static void at_command(QTestState *q, const char *command, const char *reply)
{
    send_packet(q, BULK_AT, (const uint8_t *)command, strlen(command));
    receive_request(q, BULK_AT);
    qtest_clock_step(q, MICROFRAME);
    expect_reply(q, reply);
}

static void autoset_idle(void)
{
    QTestState *q = start();
    uint8_t packet[HS_PACKET];

    memset(packet, '\r', sizeof(packet));
    memcpy(packet, "AT+CGMI\r", 8);
    /* Route only the local EP1 TX completion to the SoC. */
    qtest_writew(q, INTRTXE, 2);
    qtest_writew(q, INTRRXE, 0);
    qtest_writeb(q, INTRUSBE, 0);
    qtest_writew(q, TXMAXP, sizeof(packet));
    qtest_writeb(q, TXTYPE, BULK_AT);
    qtest_writeb(q, TXCSR + 1, 0x80); /* AUTOSET */
    qtest_clock_step(q, 2 * MICROFRAME); /* drain setup's service event */
    fifo_write(q, 1, packet, sizeof(packet) - 1);
    qtest_clock_step(q, MICROFRAME);
    g_assert_cmphex(qtest_readw(q, INTRTX), ==, 0);
    g_assert_cmphex(qtest_readb(q, USB_IRQ_IP), ==, 0);
    qtest_writeb(q, FIFO(1), packet[sizeof(packet) - 1]);
    qtest_clock_step(q, MICROFRAME - 1);
    g_assert_cmphex(qtest_readb(q, USB_IRQ_IP), ==, 0);
    qtest_clock_step(q, 1);
    g_assert_cmphex(qtest_readb(q, USB_IRQ_IP), ==, 1);
    g_assert_cmphex(qtest_readw(q, INTRTX), ==, 2); /* read-to-clear */
    g_assert_cmphex(qtest_readb(q, USB_IRQ_IP), ==, 0);
    g_assert_cmphex(qtest_readb(q, TXCSR), ==, 0);
    receive_request(q, BULK_AT);
    qtest_clock_step(q, MICROFRAME);
    expect_reply(q, "AT+CGMI\r\r\nLierda\r\nOK\r\n");
    listenai_test_quit(q);
}

static void retry_in(const void *opaque)
{
    bool dma = GPOINTER_TO_UINT(opaque);
    const char reply[] = "\r\n+QNETDEVSTATUS: 1\r\n";
    uint8_t memory[sizeof(reply)] = {0};
    QTestState *q = start();

    at_command(q, "ATE0\r", "ATE0\r\r\nOK\r\n");
    at_command(q, "AT+QCFG=\"urc/delay\",5\r", "\r\nOK\r\n");
    at_command(q, "AT+QNETDEVCTL=3,1,1\r", "\r\nOK\r\n");
    if (dma) {
        qtest_memset(q, DMA_BUFFER, 0xa5, sizeof(memory));
        qtest_writeb(q, RXCSR + 1, 0x20); /* DMAENAB */
        qtest_writel(q, DMA_ADDR, DMA_BUFFER);
        qtest_writel(q, DMA_COUNT, sizeof(reply) - 1);
        qtest_writew(q, DMA_CONTROL, 0x29); /* local EP2, IRQ, mode 0 IN */
    }
    receive_request(q, BULK_AT);
    assert_nak(q);
    if (dma) {
        g_assert_cmphex(qtest_readl(q, DMA_INTR), ==, 0);
        g_assert_cmphex(qtest_readl(q, DMA_ADDR), ==, DMA_BUFFER);
        g_assert_cmpuint(qtest_readl(q, DMA_COUNT), ==, sizeof(reply) - 1);
    }
    /* Only virtual time advances while the delayed URC becomes available. */
    qtest_clock_step(q, 5000000 + MICROFRAME);
    if (dma) {
        g_assert_cmphex(qtest_readl(q, DMA_INTR), ==, 1);
        g_assert_cmphex(qtest_readl(q, DMA_ADDR), ==,
                        DMA_BUFFER + sizeof(reply) - 1);
        g_assert_cmpuint(qtest_readl(q, DMA_COUNT), ==, 0);
        qtest_memread(q, DMA_BUFFER, memory, sizeof(memory));
        g_assert_cmpmem(memory, sizeof(reply) - 1, reply, sizeof(reply) - 1);
        g_assert_cmphex(memory[sizeof(reply) - 1], ==, 0xa5);
    } else {
        expect_reply(q, reply);
    }
    listenai_test_quit(q);
}

static QDict *status(QTestState *q)
{
    g_autoptr(QDict) result = qtest_qmp(q, "{'execute':'qom-get',"
        "'arguments':{'path':'/machine','property':'x-lisem-modem-status'}}");
    QObject *value = qobject_from_json(qdict_get_str(result, "return"),
                                       &error_abort);
    return qobject_to(QDict, value);
}

static void set_control(QTestState *q, int64_t generation, const char *member,
                        const char *error_text)
{
    g_autofree char *json = g_strdup_printf(
        "{\"usb_generation\":%" PRId64 ",%s}", generation, member);
    g_autoptr(QDict) result = qtest_qmp(q, "{'execute':'qom-set',"
        "'arguments':{'path':'/machine','property':'x-lisem-nt26-control',"
        "'value':%s}}", json);
    if (error_text) {
        QDict *error = qdict_get_qdict(result, "error");
        g_assert_nonnull(error);
        g_assert_nonnull(strstr(qdict_get_str(error, "desc"), error_text));
    } else {
        g_assert_true(qdict_haskey(result, "return"));
    }
}

static void cancel_reconnect(void)
{
    QTestState *q = start();
    g_autoptr(QDict) initial = status(q);
    int64_t generation = qdict_get_int(initial, "usb_generation");

    at_command(q, "AT+QSCLK=1\r", "AT+QSCLK=1\r\r\nOK\r\n");
    qtest_writeb(q, RXCSR + 1, 0x20);
    qtest_writel(q, DMA_ADDR, DMA_BUFFER);
    qtest_writel(q, DMA_COUNT, 16);
    qtest_writew(q, DMA_CONTROL, 0x29);
    receive_request(q, BULK_AT);
    assert_nak(q);
    qtest_writel(q, 0x48100000, 0x01c00002); /* DTR high enters sleep */
    g_assert_cmphex(qtest_readb(q, INTRUSB) & 0x20, ==, 0x20);
    qtest_clock_step(q, 2 * MICROFRAME);
    g_assert_cmphex(qtest_readb(q, RXCSR), ==, 0);
    g_assert_cmphex(qtest_readw(q, DMA_CONTROL), ==, 0);
    g_assert_cmphex(qtest_readl(q, DMA_INTR), ==, 0);
    g_assert_cmphex(qtest_readw(q, INTRRX), ==, 0);
    qtest_writel(q, 0x48100000, 0x01400002); /* DTR low wakes the modem */
    g_assert_cmphex(qtest_readb(q, INTRUSB) & 0x10, ==, 0x10);
    enumerate(q);
    set_control(q, generation, "\"sim_present\":false", "stale NT26");
    at_command(q, "AT+CPIN?\r", "AT+CPIN?\r\r\n+CPIN: READY\r\nOK\r\n");
    listenai_test_quit(q);
}

/* A directed ARP reply exercises the packaged bridge without external IO. */
static const uint8_t arp_request[] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0, 0, 0x26, 8, 6,
    0, 1, 8, 0, 6, 4, 0, 1, 2, 0, 0, 0, 0, 0x26, 192, 0, 2, 2,
    0, 0, 0, 0, 0, 0, 192, 0, 2, 1,
};

static void network_gate(const void *opaque)
{
    bool with_bridge = GPOINTER_TO_UINT(opaque);
    if (with_bridge && !network_library) {
        g_test_skip("Set LISEM_MODEM_NETWORK_LIBRARY to the Ethernet bridge");
        return;
    }
    if (with_bridge) {
        g_setenv("LISEM_MODEM_NETWORK_LIBRARY", network_library, true);
    } else {
        g_unsetenv("LISEM_MODEM_NETWORK_LIBRARY");
    }
    QTestState *q = start();
    g_autoptr(QDict) initial = status(q);
    int64_t gen = qdict_get_int(initial, "usb_generation");

    at_command(q, "AT+QNETDEVCTL=3,1,0\r", "AT+QNETDEVCTL=3,1,0\r\r\nOK\r\n");
    g_assert_false(qdict_get_bool(initial, "network_enabled"));
    send_packet(q, BULK_ECM, arp_request, sizeof(arp_request));
    receive_request(q, BULK_ECM);
    assert_nak(q);
    set_control(q, gen, "\"network_enabled\":1", "requires one boolean");
    set_control(q, gen, "\"network_enabled\":true",
                with_bridge ? NULL : "requires the packaged Ethernet bridge");
    assert_nak(q); /* An OUT accepted while disabled must not be replayed. */
    if (with_bridge) {
        uint8_t reply[HS_PACKET];
        send_packet(q, BULK_ECM, arp_request, sizeof(arp_request));
        qtest_clock_step(q, MICROFRAME);
        g_assert_cmpuint(read_packet(q, reply, sizeof(reply)), >=, 42);
        g_assert_cmpmem(reply, 6, arp_request + 6, 6);
        g_assert_cmphex(lduw_be_p(reply + 12), ==, 0x0806);
        g_assert_cmphex(lduw_be_p(reply + 20), ==, 2);
        g_assert_cmpmem(reply + 28, 4, arp_request + 38, 4);
        g_assert_cmpmem(reply + 32, 10, arp_request + 22, 10);
        set_control(q, gen, "\"network_enabled\":false", NULL);
        send_packet(q, BULK_ECM, arp_request, sizeof(arp_request));
        receive_request(q, BULK_ECM);
        assert_nak(q);
    }
    g_autoptr(QDict) final = status(q);
    g_assert_false(qdict_get_bool(final, "network_enabled"));
    g_assert_true(qdict_get_bool(final, "pdp_active"));
    g_assert_cmpint(qdict_get_int(final, "ecm_tx_frames"), ==, with_bridge);
    listenai_test_quit(q);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    network_library = g_strdup(g_getenv("LISEM_MODEM_NETWORK_LIBRARY"));
    qtest_add_func("listenai/nt26/pio-autoset-idle", autoset_idle);
    qtest_add_data_func("listenai/nt26/pio-nak-retry", NULL, retry_in);
    qtest_add_data_func("listenai/nt26/dma-nak-retry", GUINT_TO_POINTER(1),
                        retry_in);
    qtest_add_func("listenai/nt26/cancel-reconnect", cancel_reconnect);
    qtest_add_data_func("listenai/nt26/network-disabled", NULL, network_gate);
    qtest_add_data_func("listenai/nt26/network-switch", GUINT_TO_POINTER(1),
                        network_gate);
    int ret = g_test_run();
    g_free(network_library);
    return ret;
}
