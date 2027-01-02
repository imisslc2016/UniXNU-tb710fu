/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host-side unit tests for the TB710FU input subsystem.
 *
 * Compiled and run by scripts/check-tb710fu-input-host.py with the distribution
 * C compiler. Nothing here touches IOKit: the GENI engine, the NT36532 wire
 * protocol and the SPMI arbiter are driven through the same callback interfaces
 * the probe installs, against software models of the hardware.
 *
 * The models are deliberately strict about what they answer: a GENI register
 * read returns the modelled word (so an unmodelled write shows up as a failed
 * expectation instead of being silently swallowed), and the NVT model decodes
 * the page-select/write/read opcodes so the transport is exercised end to end.
 */

#include "Tb710fuBacklightCore.h"
#include "Tb710fuGeni.h"
#include "Tb710fuHid.h"
#include "Tb710fuInputConfig.h"
#include "Tb710fuInputHardware.h"
#include "Tb710fuKeys.h"
#include "Tb710fuNvt.h"
#include "Tb710fuPogoGestures.h"
#include "Tb710fuCps8601.h"
#include "Tb710fuNvtFirmware.h"
#include "Tb710fuPogoTrackpad.h"
#include "Tb710fuPogoLed.h"
#include "Tb710fuSpmi.h"
#include "Tb710fuTracker.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_checks;
static int g_failures;

static int contains_bytes(const uint8_t *bytes, size_t byte_count,
                          const uint8_t *sequence, size_t sequence_count)
{
    size_t offset;

    if (!bytes || !sequence || sequence_count == 0u || sequence_count > byte_count) return 0;
    for (offset = 0u; offset <= byte_count - sequence_count; ++offset) {
        if (memcmp(bytes + offset, sequence, sequence_count) == 0) return 1;
    }
    return 0;
}

#define CHECK(condition)                                                               \
    do {                                                                               \
        g_checks++;                                                                    \
        if (!(condition)) {                                                            \
            g_failures++;                                                              \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                \
        }                                                                              \
    } while (0)

#define CHECK_EQ(value, expected)                                                      \
    do {                                                                               \
        const long long got_ = (long long)(value);                                     \
        const long long want_ = (long long)(expected);                                 \
        g_checks++;                                                                    \
        if (got_ != want_) {                                                           \
            g_failures++;                                                              \
            printf("FAIL %s:%d: %s = %lld, expected %lld\n", __FILE__, __LINE__,       \
                   #value, got_, want_);                                               \
        }                                                                              \
    } while (0)

/* ================================ GENI model ================================ */

struct geni_model {
    uint32_t regs[0x1000 / 4];   /* GENI registers reach 0xE30 */
    uint32_t tx[256];
    int tx_count;
    uint32_t rx[256];
    int rx_count;
    unsigned rx_last_valid;
    uint32_t irq;
    int cmd_pending;
    int cmd_opcode;
    size_t cmd_len;
    unsigned fuse_reads;
    unsigned reads;
    unsigned irq_enables;
    int mask_watermarks;
    int no_completion;
    int cancel_ack;
    unsigned delay_us;
};

static struct geni_model *model_of(void *ctx)
{
    return (struct geni_model *)ctx;
}

static void model_complete(struct geni_model *model)
{
    int i;

    if (!model->cmd_pending) return;
    if (model->cmd_opcode == (int)TB710FU_GENI_M_CMD_TX_ONLY) {
        if ((size_t)(model->tx_count * 4) < model->cmd_len) return;   /* still filling */
        model->irq |= TB710FU_GENI_M_CMD_DONE;
        model->cmd_pending = 0;
        model->tx_count = 0;
        return;
    }
    if (model->cmd_opcode == (int)TB710FU_GENI_M_CMD_RX_ONLY) {
        const int words = (int)((model->cmd_len + 3u) / 4u);

        model->rx_count = 0;
        while (model->rx_count < words && model->rx_count < 256) model->rx[model->rx_count++] = 0u;
        model->rx_last_valid = (unsigned)(model->cmd_len & 3u);
        if (model->rx_last_valid == 0u) model->rx_last_valid = 4u;
        model->irq |= TB710FU_GENI_M_CMD_DONE | TB710FU_GENI_M_RX_FIFO_LAST;
        model->cmd_pending = 0;
        return;
    }
    if ((size_t)(model->tx_count * 4) < model->cmd_len) return;   /* still filling */
    /* SPI loopback: the slave shifts back what was shifted in. */
    model->rx_count = 0;
    for (i = 0; i < model->tx_count; ++i) model->rx[model->rx_count++] = model->tx[i];
    model->rx_last_valid = (unsigned)(model->cmd_len & 3u);
    if (model->rx_last_valid == 0u) model->rx_last_valid = 4u;
    model->irq |= TB710FU_GENI_M_CMD_DONE | TB710FU_GENI_M_RX_FIFO_LAST;
    model->cmd_pending = 0;
    model->tx_count = 0;
}

static uint32_t model_read(void *ctx, uint32_t offset)
{
    struct geni_model *model = model_of(ctx);

    model->reads++;
    switch (offset) {
    case TB710FU_GENI_IF_DISABLE_RO:
        model->fuse_reads++;
        return model->regs[offset / 4];
    case TB710FU_GENI_M_IRQ_STATUS:
        if (!model->no_completion) model_complete(model);
        return model->mask_watermarks ? model->irq & TB710FU_GENI_M_CMD_DONE : model->irq;
    case TB710FU_GENI_TX_FIFO_STATUS:
        return (uint32_t)model->tx_count;
    case TB710FU_GENI_RX_FIFO_STATUS: {
        uint32_t status = (uint32_t)model->rx_count;

        if (model->rx_count > 0)
            status |= TB710FU_GENI_RX_LAST |
                      ((uint32_t)(model->rx_last_valid & 7u) << TB710FU_GENI_RX_LAST_VALID_SHIFT);
        return status;
    }
    case TB710FU_GENI_RX_FIFO: {
        uint32_t word = 0u;

        if (model->rx_count > 0) {
            word = model->rx[0];
            memmove(&model->rx[0], &model->rx[1], sizeof(model->rx[0]) * (size_t)(model->rx_count - 1));
            model->rx_count--;
            if (model->rx_count == 0) {
                model->irq &= ~(TB710FU_GENI_M_RX_FIFO_LAST | TB710FU_GENI_M_RX_FIFO_WATERMARK);
            }
        }
        return word;
    }
    default:
        return model->regs[offset / 4];
    }
}

static void model_write(void *ctx, uint32_t offset, uint32_t value)
{
    struct geni_model *model = model_of(ctx);

    if (offset == TB710FU_GENI_IRQ_EN && value != 0u) model->irq_enables++;
    switch (offset) {
    case TB710FU_GENI_TX_FIFO:
        if (model->tx_count < 256) model->tx[model->tx_count++] = value;
        return;
    case TB710FU_GENI_M_CMD0:
        model->cmd_pending = 1;
        model->cmd_opcode = (int)((value >> TB710FU_GENI_M_OPCODE_SHIFT) & 0x7u);
        model->cmd_len = (size_t)model->regs[TB710FU_GENI_SPI_TX_TRANS_LEN / 4];
        if (model->cmd_opcode == (int)TB710FU_GENI_M_CMD_RX_ONLY ||
            model->cmd_opcode == (int)TB710FU_GENI_M_CMD_TX_RX)
            model->cmd_len = (size_t)model->regs[TB710FU_GENI_SPI_RX_TRANS_LEN / 4];
        model->irq = 0u;
        return;
    case TB710FU_GENI_M_CMD_CTRL:
        if ((value & TB710FU_GENI_M_CMD_CANCEL) != 0u && model->cancel_ack)
            model->irq |= TB710FU_GENI_M_CMD_CANCEL_DONE;
        if ((value & TB710FU_GENI_M_CMD_ABORT) != 0u && model->cancel_ack)
            model->irq |= TB710FU_GENI_M_CMD_ABORT_DONE;
        return;
    case TB710FU_GENI_M_IRQ_CLEAR:
        model->irq &= ~value;
        return;
    default:
        model->regs[offset / 4] = value;
        return;
    }
}

static uint32_t model_read_wrapper(void *ctx, uint32_t offset)
{
    struct geni_model *model = model_of(ctx);

    if (offset == TB710FU_QUP_HW_VER) return model->regs[0x100 / 4];
    return 0u;
}

static void model_delay_us(void *ctx, unsigned microseconds)
{
    model_of(ctx)->delay_us += microseconds;
}

static void geni_model_reset(struct geni_model *model, struct tb710fu_geni_spi *spi)
{
    memset(model, 0, sizeof(*model));
    memset(spi, 0, sizeof(*spi));
    model->regs[TB710FU_GENI_FW_REVISION_RO / 4] = (TB710FU_GENI_PROTO_SPI << TB710FU_GENI_FW_PROTO_SHIFT) | 0x30u;
    /* QUPv3 3.10: depth field is 8 bits wide, FIFO 16 words of 32 bits. */
    model->regs[0x100 / 4] = 0x300A0000u;
    model->regs[TB710FU_GENI_HW_PARAM_0 / 4] = (32u << 24) | (16u << 16);
    model->regs[TB710FU_GENI_DMA_MODE_EN / 4] = 0u;
    spi->io.read = model_read;
    spi->io.write = model_write;
    spi->io.read_wrapper = model_read_wrapper;
    spi->io.delay_us = model_delay_us;
    spi->io.ctx = model;
    spi->poll_limit = 64u;
    spi->poll_only = 1;   /* the probe services completion by polling */
}

static void test_geni(void)
{
    struct geni_model model;
    struct tb710fu_geni_spi spi;
    uint8_t tx[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    uint8_t rx[8];
    int result;

    geni_model_reset(&model, &spi);
    CHECK_EQ(tb710fu_geni_read_info(&spi, 0), TB710FU_GENI_OK);
    CHECK_EQ(model.fuse_reads, 0u);           /* 0x64 is never read during bring-up */
    CHECK_EQ(spi.info.protocol, TB710FU_GENI_PROTO_SPI);
    CHECK_EQ(spi.info.tx_fifo_depth, 16u);
    CHECK_EQ(spi.info.fifo_width_bits, 32u);

    /* An unclocked window reads all ones: no device, and nothing is written. */
    geni_model_reset(&model, &spi);
    model.regs[TB710FU_GENI_FW_REVISION_RO / 4] = 0xFFFFFFFFu;
    CHECK_EQ(tb710fu_geni_read_info(&spi, 0), TB710FU_GENI_ERR_NODEV);
    CHECK_EQ(model.reads > 0u, 1);

    /* Explicit fuse probe is the only path that touches 0x64. */
    geni_model_reset(&model, &spi);
    model.regs[TB710FU_GENI_IF_DISABLE_RO / 4] = TB710FU_GENI_FIFO_IF_DISABLE;
    CHECK_EQ(tb710fu_geni_read_info(&spi, 1), TB710FU_GENI_OK);
    CHECK_EQ(model.fuse_reads, 1u);
    CHECK_EQ(spi.info.fifo_disabled, 1);
    CHECK_EQ(tb710fu_geni_init(&spi), TB710FU_GENI_ERR_NOTSUP);
    CHECK_EQ(spi.state, TB710FU_GENI_ERROR);

    /* A non-SPI protocol is refused instead of being driven as SPI. */
    geni_model_reset(&model, &spi);
    model.regs[TB710FU_GENI_FW_REVISION_RO / 4] = (2u << TB710FU_GENI_FW_PROTO_SHIFT);
    CHECK_EQ(tb710fu_geni_init(&spi), TB710FU_GENI_ERR_PROTO);

    /* Bring-up, divider and mode. */
    geni_model_reset(&model, &spi);
    CHECK_EQ(tb710fu_geni_init(&spi), TB710FU_GENI_OK);
    CHECK_EQ(spi.state, TB710FU_GENI_IDLE);
    CHECK_EQ(model.regs[TB710FU_GENI_IRQ_EN / 4], 0u);   /* polled: no interrupt */
    CHECK_EQ(model.irq_enables, 0u);                     /* including during setup */
    CHECK_EQ(model.regs[TB710FU_GENI_RX_WATERMARK / 4], 13u);
    CHECK_EQ(tb710fu_geni_set_clock(&spi, 9600000u, 19200000u, 0u), TB710FU_GENI_OK);
    CHECK_EQ(model.regs[TB710FU_GENI_SER_M_CLK_CFG / 4],
             (2u << TB710FU_GENI_CLK_DIV_SHIFT) | TB710FU_GENI_SER_CLK_EN);
    CHECK_EQ(model.regs[TB710FU_GENI_CLK_SEL / 4], 0u);
    CHECK_EQ(tb710fu_geni_setup(&spi, TB710FU_SPI_MODE_CPOL | TB710FU_SPI_MODE_CPHA, 0u),
             TB710FU_GENI_OK);
    CHECK_EQ(model.regs[TB710FU_GENI_SPI_CPHA / 4], TB710FU_GENI_CPHA_BIT);
    CHECK_EQ(model.regs[TB710FU_GENI_SPI_CPOL / 4], TB710FU_GENI_CPOL_BIT);
    CHECK_EQ(model.regs[TB710FU_GENI_SPI_DEMUX_SEL / 4], 0u);

    /* Full duplex loopback: what went into the FIFO comes back byte for byte. */
    memset(rx, 0, sizeof(rx));
    model.mask_watermarks = 1;
    CHECK_EQ(tb710fu_geni_transfer(&spi, tx, rx, sizeof(tx), 0), TB710FU_GENI_OK);
    CHECK_EQ(model.cmd_opcode, 3);  /* SM8650 driver composes the TX and RX bits */
    CHECK_EQ(memcmp(tx, rx, sizeof(tx)), 0);
    CHECK_EQ(spi.state, TB710FU_GENI_IDLE);
    CHECK_EQ(model.regs[TB710FU_GENI_SPI_WORD_LEN / 4],
             (8u - TB710FU_GENI_WORD_LEN_MIN) & 0x3FFu);

    /* TX only. */
    CHECK_EQ(tb710fu_geni_transfer(&spi, tx, NULL, 4u, 0), TB710FU_GENI_OK);

    /* RX only returns zeroes in the model. */
    memset(rx, 0xFF, sizeof(rx));
    CHECK_EQ(tb710fu_geni_transfer(&spi, NULL, rx, 4u, 0), TB710FU_GENI_OK);
    CHECK_EQ(rx[0], 0u);

    /* Wrong length is a program error, not a bus error. */
    CHECK_EQ(tb710fu_geni_transfer(&spi, NULL, NULL, 4u, 0), TB710FU_GENI_ERR_PARAM);

    /* A dead engine times out, snapshots its state and recovers through cancel. */
    geni_model_reset(&model, &spi);
    model.no_completion = 1;
    model.cancel_ack = 1;
    CHECK_EQ(tb710fu_geni_init(&spi), TB710FU_GENI_OK);
    CHECK_EQ(tb710fu_geni_set_clock(&spi, 9600000u, 19200000u, 0u), TB710FU_GENI_OK);
    result = tb710fu_geni_transfer(&spi, tx, rx, 4u, 0);
    CHECK_EQ(result, TB710FU_GENI_ERR_TIMEOUT);
    CHECK_EQ(spi.snap_valid, 1);
    CHECK_EQ(spi.state, TB710FU_GENI_IDLE);

    /* Without an acknowledgement the engine ends in the error state. */
    geni_model_reset(&model, &spi);
    model.no_completion = 1;
    CHECK_EQ(tb710fu_geni_init(&spi), TB710FU_GENI_OK);
    CHECK_EQ(tb710fu_geni_set_clock(&spi, 9600000u, 19200000u, 0u), TB710FU_GENI_OK);
    CHECK_EQ(tb710fu_geni_transfer(&spi, tx, rx, 4u, 0), TB710FU_GENI_ERR_TIMEOUT);
    CHECK_EQ(spi.state, TB710FU_GENI_ERROR);
}

/* ================================= NVT model ================================ */

struct nvt_model {
    uint8_t memory[0x200000];
    uint32_t page;
    unsigned transfers;
    unsigned pen_writes, pen_accept_at;
    int fail;
};

static int nvt_model_xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    struct nvt_model *model = (struct nvt_model *)ctx;
    uint32_t address;

    if (!tx || len == 0u) return -1;
    model->transfers++;
    if (model->fail) return -1;
    if (len == 3u && tx[0] == 0xFFu) {
        model->page = ((uint32_t)tx[1] << 15) | ((uint32_t)tx[2] << 7);
        return 0;
    }
    if ((tx[0] & 0x80u) != 0u) {
        address = model->page + (uint32_t)(tx[0] & 0x7Fu);
        if (address + len - 1u > sizeof(model->memory)) return -1;
        memcpy(&model->memory[address], &tx[1], len - 1u);
        if (address == TB710FU_NVT_EVENT_BUF + TB710FU_NVT_EVENT_HOST_CMD &&
            len == 3u && (tx[1] == TB710FU_NVT_HOST_CMD_PEN ||
                          tx[1] == TB710FU_NVT_HOST_CMD_HAPTICS)) {
            if (++model->pen_writes == model->pen_accept_at) model->memory[address] = 0;
        }
        return 0;
    }
    address = model->page + (uint32_t)(tx[0] & 0x7Fu);
    if (address + len - 2u > sizeof(model->memory)) return -1;
    if (rx) {
        size_t i;

        rx[0] = 0u;
        if (len > 1u) rx[1] = 0u;
        for (i = 2u; i < len; ++i) rx[i] = model->memory[address + i - 2u];
    }
    return 0;
}

/* The controller's burst carries one leading byte that the read path strips
 * (frame[0] in tb710fu_nvt_read_frame), so a frame written in the decoder's
 * coordinates lives one byte before the event buffer. */
static uint32_t nvt_frame_base(uint32_t event_buf)
{
    return event_buf - 1u;
}

static void nvt_put_word(struct nvt_model *model, uint32_t address, int16_t value)
{
    model->memory[address] = (uint8_t)(value & 0xFF);
    model->memory[address + 1u] = (uint8_t)((value >> 8) & 0xFF);
}

static void nvt_fill_matrix(struct nvt_model *model, uint32_t base, int16_t value)
{
    size_t i;

    for (i = 0; i < TB710FU_NVT_NODES; ++i)
        nvt_put_word(model, base + TB710FU_NVT_MATRIX_OFFSET + (uint32_t)i * 2u, value);
}

static void nvt_make_frame(struct nvt_model *model, uint32_t event_buf, unsigned type,
                           unsigned counter)
{
    uint8_t *frame = &model->memory[nvt_frame_base(event_buf)];
    const uint32_t peek = TB710FU_NVT_PEEK_OFFSET;

    memset(frame, 0, TB710FU_NVT_FRAME_BYTES);
    frame[peek + TB710FU_NVT_PEEK_COUNTER] = (uint8_t)(counter & 0xFF);
    frame[peek + TB710FU_NVT_PEEK_COUNTER + 1u] = (uint8_t)((counter >> 8) & 0xFF);
    frame[peek + TB710FU_NVT_PEEK_MARKER] = 0xAAu;
    frame[peek + TB710FU_NVT_PEEK_MARKER + 1u] = 0x55u;
    frame[peek + TB710FU_NVT_PEEK_MARKER_INV] = 0x55u;
    frame[peek + TB710FU_NVT_PEEK_MARKER_INV + 1u] = 0xAAu;
    frame[peek + TB710FU_NVT_PEEK_TYPE] = (uint8_t)type;
}

static void test_nvt_resume_recovery(void)
{
    struct tb710fu_nvt_fault_run run = {0};
    struct tb710fu_nvt_point points[TB710FU_NVT_MAX_CONTACTS];
    uint8_t report[TB710FU_NVT_POINT_REPORT_BYTES] = {0};
    unsigned i, j;
    int count;

    CHECK_EQ(tb710fu_nvt_prefix_kind(NULL, 6), TB710FU_NVT_UNREAD);
    CHECK_EQ(tb710fu_nvt_prefix_kind(report, 5), TB710FU_NVT_UNREAD);
    /* An idle first point, with or without an earlier wake, never masks a later run. */
    for (j = 0; j < 2u; ++j) {
        memset(report, j ? 0xff : 0, sizeof(report));
        CHECK_EQ(tb710fu_nvt_prefix_kind(report, 6), j ? TB710FU_NVT_FF : TB710FU_NVT_ZERO);
        for (i = 0; i < 16u; ++i)
            CHECK_EQ(tb710fu_nvt_recovery_due(&run, tb710fu_nvt_prefix_kind(report, 6)), 0);
        CHECK_EQ(tb710fu_nvt_decode_points(report, sizeof(report), 3200u, 2000u, points, 10), 0);
        memset(report, 0x77, 6);
        CHECK_EQ(tb710fu_nvt_prefix_kind(report, 6), TB710FU_NVT_HANDSHAKE);
        CHECK_EQ(tb710fu_nvt_decode_points(report, sizeof(report), 3200u, 2000u, points, 10),
                 TB710FU_NVT_ERR_FRAME);
        for (i = 1; i <= 11u; ++i)
            CHECK_EQ(tb710fu_nvt_recovery_due(&run, tb710fu_nvt_prefix_kind(report, 6)), i >= 10u);
        CHECK_EQ(run.streak, 10u);
    }
    report[5] = 0u;
    count = tb710fu_nvt_decode_points(report, sizeof(report), 3200u, 2000u,
                                      points, TB710FU_NVT_MAX_CONTACTS);
    CHECK_EQ(count, 0);
    CHECK_EQ(tb710fu_nvt_prefix_kind(report, 6), TB710FU_NVT_OTHER);
    CHECK_EQ(tb710fu_nvt_recovery_due(&run, TB710FU_NVT_OTHER), 0);
    CHECK_EQ(run.streak, 0u);
    for (i = 0; i < 6u; ++i) report[i] = (i & 1u) ? 0xfdu : 0xfeu;
    CHECK_EQ(tb710fu_nvt_prefix_kind(report, 6), TB710FU_NVT_WATCHDOG);
    CHECK_EQ(tb710fu_nvt_decode_points(report, sizeof(report), 3200u, 2000u, points, 10),
             TB710FU_NVT_ERR_FRAME);
    for (i = 0; i < 9; ++i) CHECK_EQ(tb710fu_nvt_recovery_due(&run, TB710FU_NVT_WATCHDOG), 0);
    CHECK_EQ(tb710fu_nvt_recovery_due(&run, TB710FU_NVT_HANDSHAKE), 0);
    CHECK_EQ(tb710fu_nvt_recovery_due(&run, TB710FU_NVT_WATCHDOG), 0);
    CHECK_EQ(tb710fu_nvt_recovery_due(&run, TB710FU_NVT_UNREAD), 0);
    CHECK_EQ(run.streak, 0u);
    CHECK_EQ(run.faults, 0u);
    for (i = 1; i <= 20; ++i)
        CHECK_EQ(tb710fu_nvt_recovery_due(&run, i & 1u ? TB710FU_NVT_WATCHDOG :
                                          TB710FU_NVT_HANDSHAKE), i == 20u);
    CHECK_EQ(tb710fu_nvt_recovery_due(&run, TB710FU_NVT_ZERO), 0);
    CHECK_EQ(run.faults, 0u);
    for (i = 1; i <= 10; ++i)
        CHECK_EQ(tb710fu_nvt_recovery_due(&run, tb710fu_nvt_prefix_kind(report, 6)), i == 10u);
    report[4] = 0;
    CHECK_EQ(tb710fu_nvt_prefix_kind(report, 6), TB710FU_NVT_OTHER);
    /* A blank first slot does not imply that the other nine slots are empty. */
    memset(report, 0, sizeof(report));
    report[6] = 0x11u;
    CHECK_EQ(tb710fu_nvt_decode_points(report, sizeof(report), 3200u, 2000u, points, 10), 1);
}

static void test_nvt(void)
{
    static struct nvt_model model;
    struct tb710fu_nvt_bus bus;
    struct tb710fu_nvt_chip chip;
    struct tb710fu_nvt_core core;
    struct tb710fu_nvt_peek peek;
    struct tb710fu_nvt_contact contacts[TB710FU_NVT_MAX_CONTACTS];
    uint8_t scratch[256];
    uint8_t rx[TB710FU_NVT_READ_MAX];
    uint8_t frame[TB710FU_NVT_READ_BYTES];
    uint8_t data[62];
    unsigned i;

    memset(&model, 0, sizeof(model));
    bus.xfer = nvt_model_xfer;
    bus.delay_ms = NULL;
    bus.ctx = &model;

    CHECK_EQ(tb710fu_nvt_chip_init(&chip, &bus, scratch, sizeof(scratch), rx, sizeof(rx)),
             TB710FU_NVT_OK);
    CHECK_EQ(tb710fu_nvt_chip_init(&chip, &bus, scratch, 2u, rx, sizeof(rx)),
             TB710FU_NVT_ERR_PARAM);

    model.pen_accept_at = 2;
    CHECK_EQ(tb710fu_nvt_set_pen_support(&chip, 1), TB710FU_NVT_OK);
    CHECK_EQ(model.pen_writes, 2u);
    CHECK_EQ(model.memory[chip.event_buf + TB710FU_NVT_EVENT_HOST_CMD + 1], 1u);
    model.pen_writes = 0;
    model.pen_accept_at = 1;
    CHECK_EQ(tb710fu_nvt_set_pen_support(&chip, 0), TB710FU_NVT_OK);
    CHECK_EQ(model.pen_writes, 1u);
    CHECK_EQ(model.memory[chip.event_buf + TB710FU_NVT_EVENT_HOST_CMD + 1], 0u);
    model.pen_writes = 0;
    model.pen_accept_at = 0;
    CHECK_EQ(tb710fu_nvt_set_pen_support(&chip, 1), TB710FU_NVT_ERR_TIMEOUT);
    CHECK_EQ(model.pen_writes, 5u);
    for (int searching = 0; searching <= 1; ++searching) {
        model.pen_writes = 0;
        model.pen_accept_at = 2;
        CHECK_EQ(tb710fu_nvt_set_pen_pairing(&chip, searching), TB710FU_NVT_OK);
        CHECK_EQ(model.pen_writes, 2u);
        CHECK_EQ(model.memory[chip.event_buf + TB710FU_NVT_EVENT_HOST_CMD + 1], searching ? 2 : 3);
    }
    {
        struct tb710fu_nvt_pen_cmd cmd;
        const uint32_t host_cmd = chip.event_buf + TB710FU_NVT_EVENT_HOST_CMD;
        unsigned transfers;
        tb710fu_nvt_pen_begin(&cmd, 1);
        model.pen_accept_at = model.pen_writes + 1u;
        tb710fu_nvt_pen_step(&chip, &cmd, 100u);
        CHECK(cmd.pending && cmd.waiting_ack);
        CHECK_EQ(cmd.due_ns, 20000100u);
        CHECK_EQ(tb710fu_nvt_pen_wait_ms(&cmd, 0, 100u, 50u), 20u);
        CHECK_EQ(tb710fu_nvt_pen_wait_ms(&cmd, 0, 16000100u, 16u), 4u);
        CHECK_EQ(tb710fu_nvt_pen_wait_ms(&cmd, 100u, cmd.due_ns, 2u), 0u);
        CHECK_EQ(tb710fu_nvt_pen_wait_ms(&cmd, 0, cmd.due_ns + 1u, 50u), 0u);
        CHECK_EQ(model.memory[host_cmd + 1u], 1u);
        /* Interleaved reads may change the SPI page during the ACK wait. */
        CHECK_EQ(tb710fu_nvt_read(&chip, 0x1fb104u, data, 1u), TB710FU_NVT_OK);
        transfers = model.transfers;
        tb710fu_nvt_pen_step(&chip, &cmd, cmd.due_ns - 1u);
        CHECK_EQ(transfers, model.transfers);
        tb710fu_nvt_pen_step(&chip, &cmd, cmd.due_ns);
        CHECK(!cmd.pending && cmd.rc == TB710FU_NVT_OK && cmd.attempts == 1u);
        CHECK_EQ(model.page, host_cmd & ~0x7fu);
        /* A transport error on the ACK read must not accept stale zeroes. */
        tb710fu_nvt_pen_begin(&cmd, 0);
        model.pen_accept_at = model.pen_writes + 1u;
        tb710fu_nvt_pen_step(&chip, &cmd, 0);
        CHECK_EQ(model.memory[host_cmd + 1u], 0u);
        model.fail = 1;
        tb710fu_nvt_pen_step(&chip, &cmd, cmd.due_ns);
        CHECK(cmd.pending && !cmd.waiting_ack && cmd.rc == TB710FU_NVT_ERR_BUS);
        model.fail = 0;
        model.pen_accept_at = model.pen_writes + 1u;
        tb710fu_nvt_pen_step(&chip, &cmd, cmd.due_ns);
        tb710fu_nvt_pen_step(&chip, &cmd, cmd.due_ns);
        CHECK(!cmd.pending && cmd.rc == TB710FU_NVT_OK && cmd.attempts == 3u);
        model.fail = 1;
        tb710fu_nvt_pen_begin(&cmd, 1);
        for (unsigned j = 0; j < TB710FU_NVT_PEN_ATTEMPTS; ++j)
            tb710fu_nvt_pen_step(&chip, &cmd, cmd.due_ns);
        CHECK(!cmd.pending && cmd.rc == TB710FU_NVT_ERR_BUS);
        CHECK_EQ(cmd.attempts, TB710FU_NVT_PEN_ATTEMPTS);
        model.fail = 0;
        transfers = model.transfers;
        tb710fu_nvt_pen_step(&chip, &cmd, cmd.due_ns);
        CHECK_EQ(model.transfers, transfers);
        CHECK_EQ(tb710fu_nvt_pen_wait_ms(&cmd, 0, 1u, 500u), 500u);
        CHECK_EQ(tb710fu_nvt_pen_wait_ms(NULL, 1u, 1u, 500u), 40u);
        CHECK_EQ(tb710fu_nvt_pen_wait_ms(&cmd, 1u, 1u, 2u), 2u);
        CHECK_EQ(tb710fu_nvt_pen_wait_ms(&cmd, 1u, 35000001u, 20u), 5u);
        CHECK_EQ(tb710fu_nvt_pen_wait_ms(&cmd, 1u, 40000000u, 20u), 1u);
        CHECK_EQ(tb710fu_nvt_pen_wait_ms(&cmd, 1u, 40000001u, 20u), 0u);
        CHECK_EQ(tb710fu_nvt_pen_wait_ms(&cmd, 2u, 1u, 20u), 0u);
        cmd.pending = 1;
        cmd.due_ns = 50000001u;
        CHECK_EQ(tb710fu_nvt_pen_wait_ms(&cmd, 1u, 35000001u, 20u), 5u);
        for (int mode = 2; mode <= 3; ++mode) {
            model.pen_accept_at = model.pen_writes + 1u;
            tb710fu_nvt_pen_begin(&cmd, mode);
            tb710fu_nvt_pen_step(&chip, &cmd, 0);
            CHECK_EQ(model.memory[host_cmd + 1u], mode);
            tb710fu_nvt_pen_step(&chip, &cmd, cmd.due_ns);
            CHECK(!cmd.pending && cmd.rc == TB710FU_NVT_OK);
        }
        tb710fu_nvt_pen_begin(&cmd, 4);
        CHECK(!cmd.pending && cmd.rc == TB710FU_NVT_ERR_PARAM);
        for (int on = 0; on <= 1; ++on) {
            tb710fu_nvt_pen_haptics_begin(&cmd, on);
            CHECK(cmd.haptics && cmd.pending);
            model.pen_accept_at = model.pen_writes + 2u;
            tb710fu_nvt_pen_step(&chip, &cmd, 0);
            CHECK_EQ(model.memory[host_cmd], 0x7cu);
            CHECK_EQ(model.memory[host_cmd + 1u], on);
            CHECK_EQ(tb710fu_nvt_read(&chip, 0x1fb104u, data, 1u), TB710FU_NVT_OK);
            tb710fu_nvt_pen_step(&chip, &cmd, cmd.due_ns);
            CHECK(cmd.pending && cmd.attempts == 2u && cmd.waiting_ack);
            tb710fu_nvt_pen_step(&chip, &cmd, cmd.due_ns);
            CHECK(!cmd.pending && cmd.rc == TB710FU_NVT_OK);
            tb710fu_nvt_pen_begin(&cmd, 2);
            CHECK(!cmd.haptics);
            tb710fu_nvt_pen_step(&chip, &cmd, 0);
            CHECK_EQ(model.memory[host_cmd], 0x7bu);
        }
        transfers = model.transfers;
        tb710fu_nvt_pen_haptics_begin(&cmd, 2);
        tb710fu_nvt_pen_step(&chip, &cmd, 0);
        CHECK(!cmd.pending && cmd.rc == TB710FU_NVT_ERR_PARAM);
        CHECK_EQ(model.transfers, transfers);
    }
    model.pen_accept_at = 0;

    {
        uint8_t report[TB710FU_NVT_POINT_REPORT_BYTES] = {
            0x09, 0x7c, 0xf6, 0x4e, 0x16, 1, /* finger 1 approaches lower-right corner */
            0x0a, 0, 0, 0, 0, 1,             /* duplicated ID */
            0x11, 0x7d, 0, 0, 0, 1,          /* finger 2 is outside the panel */
            0x01, 0, 0, 0, 0, 1,             /* ID zero is invalid */
        };
        struct tb710fu_nvt_point points[TB710FU_NVT_MAX_CONTACTS];
        CHECK_EQ(tb710fu_nvt_decode_points(report, sizeof(report), 3200u, 2000u,
                                           points, TB710FU_NVT_MAX_CONTACTS), 1);
        CHECK_EQ(points[0].id, 1u);
        CHECK_EQ(points[0].x, 3199u);
        CHECK_EQ(points[0].y, 1999u);
        memset(report, 0x77, 6);
        CHECK_EQ(tb710fu_nvt_decode_points(report, sizeof(report), 3200u, 2000u,
                                           points, TB710FU_NVT_MAX_CONTACTS), TB710FU_NVT_ERR_FRAME);
    }

    /* Page-select + write + read round trip across a chunk boundary. */
    for (i = 0; i < sizeof(data); ++i) data[i] = (uint8_t)(0x40u + i);
    CHECK_EQ(tb710fu_nvt_write(&chip, 0x1FB104u, data, sizeof(data)), TB710FU_NVT_OK);
    memset(data, 0, sizeof(data));
    CHECK_EQ(tb710fu_nvt_read(&chip, 0x1FB104u, data, sizeof(data)), TB710FU_NVT_OK);
    for (i = 0; i < sizeof(data); ++i) CHECK_EQ(data[i], (uint8_t)(0x40u + i));

    /* Chip identity: NT36532 id bytes, single die. */
    memset(&model, 0, sizeof(model));
    model.memory[TB710FU_NVT_CHIP_VER_TRIM] = 0x0Eu;
    model.memory[TB710FU_NVT_CHIP_VER_TRIM + 3u] = 0x32u;
    model.memory[TB710FU_NVT_CHIP_VER_TRIM + 4u] = 0x65u;
    model.memory[TB710FU_NVT_CHIP_VER_TRIM + 5u] = 0x03u;
    model.memory[TB710FU_NVT_ENB_CASC] = 0x01u;
    CHECK_EQ(tb710fu_nvt_identify(&chip, 0), TB710FU_NVT_OK);
    CHECK_EQ(chip.identified, 1);
    CHECK_EQ(chip.is_e, 1);
    CHECK_EQ(chip.cascade, 0);
    CHECK_EQ(chip.event_buf, TB710FU_NVT_EVENT_BUF);

    /* A wrong id is refused without ever resetting the controller. */
    memset(&model, 0, sizeof(model));
    model.memory[TB710FU_NVT_CHIP_VER_TRIM + 3u] = 0x00u;
    CHECK_EQ(tb710fu_nvt_identify(&chip, 0), TB710FU_NVT_ERR_CHIP);
    CHECK_EQ(chip.identified, 0);

    /* Frame read is a single burst from the event buffer, one status byte first. */
    memset(&model, 0, sizeof(model));
    nvt_make_frame(&model, TB710FU_NVT_EVENT_BUF, TB710FU_NVT_FRAME_TYPE_TOUCH, 7u);
    CHECK_EQ(tb710fu_nvt_read_frame(&chip, frame), TB710FU_NVT_OK);
    CHECK_EQ(frame[0], 0u);
    CHECK_EQ(tb710fu_nvt_frame_parse(frame, TB710FU_NVT_FRAME_BYTES, &peek), 1);
    CHECK_EQ(peek.counter, 7u);
    CHECK_EQ(peek.type, TB710FU_NVT_FRAME_TYPE_TOUCH);
    CHECK_EQ(peek.header_ok, 1);

    /* Marker without its complement is a truncated or mid-update burst. */
    model.memory[nvt_frame_base(TB710FU_NVT_EVENT_BUF) + TB710FU_NVT_PEEK_OFFSET + TB710FU_NVT_PEEK_MARKER_INV] = 0x00u;
    CHECK_EQ(tb710fu_nvt_read_frame(&chip, frame), TB710FU_NVT_OK);
    CHECK_EQ(tb710fu_nvt_frame_parse(frame, TB710FU_NVT_FRAME_BYTES, &peek), 0);

    /* Matrix decode and node geometry. */
    nvt_make_frame(&model, TB710FU_NVT_EVENT_BUF, TB710FU_NVT_FRAME_TYPE_TOUCH, 9u);
    nvt_put_word(&model, nvt_frame_base(TB710FU_NVT_EVENT_BUF) + TB710FU_NVT_MATRIX_OFFSET, -1234);
    CHECK_EQ(tb710fu_nvt_read_frame(&chip, frame), TB710FU_NVT_OK);
    {
        int16_t matrix[TB710FU_NVT_NODES];

        tb710fu_nvt_matrix_decode(frame, matrix);
        CHECK_EQ(matrix[0], -1234);
    }
    CHECK_EQ(tb710fu_nvt_node_x(0, (int32_t)TB710FU_PANEL_WIDTH),
             (int32_t)(3200 * TB710FU_NVT_COORD_UNITS / (2 * 60)));
    CHECK(tb710fu_nvt_node_x(30, (int32_t)TB710FU_PANEL_WIDTH) / TB710FU_NVT_COORD_UNITS > 1500);
    CHECK(tb710fu_nvt_node_x(30, (int32_t)TB710FU_PANEL_WIDTH) / TB710FU_NVT_COORD_UNITS < 1700);
    CHECK(tb710fu_nvt_node_y(20, (int32_t)TB710FU_PANEL_HEIGHT) / TB710FU_NVT_COORD_UNITS > 950);
    CHECK(tb710fu_nvt_node_y(20, (int32_t)TB710FU_PANEL_HEIGHT) / TB710FU_NVT_COORD_UNITS < 1100);
    CHECK_EQ(tb710fu_nvt_node_x(-5, (int32_t)TB710FU_PANEL_WIDTH),
             tb710fu_nvt_node_x(0, (int32_t)TB710FU_PANEL_WIDTH));
    CHECK_EQ(tb710fu_nvt_node_y(99, (int32_t)TB710FU_PANEL_HEIGHT),
             tb710fu_nvt_node_y(39, (int32_t)TB710FU_PANEL_HEIGHT));

    /* Baseline seeds the reference; the next touch frame yields one contact. */
    tb710fu_nvt_core_reset(&core);
    nvt_make_frame(&model, TB710FU_NVT_EVENT_BUF, TB710FU_NVT_FRAME_TYPE_BASELINE, 10u);
    nvt_fill_matrix(&model, nvt_frame_base(TB710FU_NVT_EVENT_BUF), 5000);
    CHECK_EQ(tb710fu_nvt_read_frame(&chip, frame), TB710FU_NVT_OK);
    CHECK_EQ(tb710fu_nvt_core_process(&core, frame, (int32_t)TB710FU_PANEL_WIDTH,
                                      (int32_t)TB710FU_PANEL_HEIGHT, contacts,
                                      (int)TB710FU_NVT_MAX_CONTACTS), 0);
    CHECK_EQ(core.have_reference, 1);

    nvt_make_frame(&model, TB710FU_NVT_EVENT_BUF, TB710FU_NVT_FRAME_TYPE_TOUCH, 11u);
    nvt_fill_matrix(&model, nvt_frame_base(TB710FU_NVT_EVENT_BUF), 5000);
    for (i = 0; i < 3u; ++i) {
        unsigned r;

        for (r = 0; r < 3u; ++r) {
            const unsigned node = (unsigned)(19 + (int)r) * TB710FU_NVT_COLUMNS + (29u + i);

            nvt_put_word(&model,
                         nvt_frame_base(TB710FU_NVT_EVENT_BUF) + TB710FU_NVT_MATRIX_OFFSET +
                             node * 2u,
                         5900);
        }
    }
    CHECK_EQ(tb710fu_nvt_read_frame(&chip, frame), TB710FU_NVT_OK);
    CHECK_EQ(tb710fu_nvt_core_process(&core, frame, (int32_t)TB710FU_PANEL_WIDTH,
                                      (int32_t)TB710FU_PANEL_HEIGHT, contacts,
                                      (int)TB710FU_NVT_MAX_CONTACTS), 1);
    CHECK_EQ(contacts[0].area, 9);
    CHECK_EQ(contacts[0].peak, 900);
    CHECK(contacts[0].x > 1500 && contacts[0].x < 1750);
    CHECK(contacts[0].y > 900 && contacts[0].y < 1150);

    /* A frame whose header broke is refused, not decoded. */
    model.memory[nvt_frame_base(TB710FU_NVT_EVENT_BUF) + TB710FU_NVT_PEEK_OFFSET + TB710FU_NVT_PEEK_TYPE] = 0x77u;
    CHECK_EQ(tb710fu_nvt_read_frame(&chip, frame), TB710FU_NVT_OK);
    CHECK_EQ(tb710fu_nvt_core_process(&core, frame, (int32_t)TB710FU_PANEL_WIDTH,
                                      (int32_t)TB710FU_PANEL_HEIGHT, contacts,
                                      (int)TB710FU_NVT_MAX_CONTACTS), TB710FU_NVT_ERR_FRAME);

    /* A bus failure is reported as a bus error. */
    model.fail = 1;
    CHECK_EQ(tb710fu_nvt_read(&chip, 0x1FB104u, data, 4u), TB710FU_NVT_ERR_BUS);
    model.fail = 0;

    /* Argument checking. */
    CHECK_EQ(tb710fu_nvt_read(&chip, 0x1FB104u, data, 0u), TB710FU_NVT_ERR_PARAM);
    CHECK_EQ(tb710fu_nvt_core_process(NULL, frame, 3200, 2000, contacts, 10), TB710FU_NVT_ERR_PARAM);
}

/* ================================= tracker ================================= */

static void test_tracker(void)
{
    struct tb710fu_tracker tracker;
    struct tb710fu_track_input in[2];
    struct tb710fu_track_point out[TB710FU_TRACK_SLOTS];
    uint8_t lifted[TB710FU_TRACK_SLOTS];
    int count;
    int i;

    tb710fu_tracker_init(&tracker, (int32_t)TB710FU_HID_TOUCH_LOGICAL_X,
                         (int32_t)TB710FU_HID_TOUCH_LOGICAL_Y);
    CHECK_EQ(tracker.match_radius, 199);
    CHECK_EQ(tracker.jitter, 2);

    memset(in, 0, sizeof(in));
    in[0].x = 1600;
    in[0].y = 1000;
    in[0].pressure = 500;

    /* One finger held for five frames keeps its identifier and position. */
    for (i = 0; i < 5; ++i) {
        count = tb710fu_tracker_update(&tracker, in, 1, out, TB710FU_TRACK_SLOTS);
        CHECK_EQ(count, 1);
        CHECK_EQ(out[0].id, 1u);
        CHECK_EQ(out[0].x, 1600);
        CHECK_EQ(out[0].y, 1000);
    }

    /* A small move keeps the identifier; a jump past the gate opens a new one. */
    in[0].x = 1650;
    count = tb710fu_tracker_update(&tracker, in, 1, out, TB710FU_TRACK_SLOTS);
    CHECK_EQ(count, 1);
    CHECK_EQ(out[0].id, 1u);
    CHECK_EQ(out[0].x, 1650);

    in[0].x = 2400;
    count = tb710fu_tracker_update(&tracker, in, 1, out, TB710FU_TRACK_SLOTS);
    CHECK_EQ(count, 1);
    CHECK_EQ(out[0].id, 2u);
    CHECK_EQ(out[0].x, 2400);

    /* Two fingers keep distinct identifiers across a frame. */
    in[0].x = 1000;
    in[0].y = 500;
    in[1].x = 2000;
    in[1].y = 1500;
    count = tb710fu_tracker_update(&tracker, in, 2, out, TB710FU_TRACK_SLOTS);
    CHECK_EQ(count, 2);

    /* Clamping: a calibration overshoot can never exceed the HID maximum. */
    in[0].x = 5000;
    in[0].y = -20;
    count = tb710fu_tracker_update(&tracker, in, 1, out, TB710FU_TRACK_SLOTS);
    CHECK_EQ(count, 1);
    CHECK_EQ(out[0].x, (int32_t)TB710FU_HID_TOUCH_LOGICAL_X);
    CHECK_EQ(out[0].y, 0);

    /* Aging: absent for max_missing frames, still pending; then dropped. */
    tb710fu_tracker_init(&tracker, 3199, 1999);
    in[0].x = 100;
    in[0].y = 100;
    CHECK_EQ(tb710fu_tracker_update(&tracker, in, 1, out, TB710FU_TRACK_SLOTS), 1);
    CHECK_EQ(tb710fu_tracker_update(&tracker, in, 0, out, TB710FU_TRACK_SLOTS), 0);
    CHECK_EQ(tb710fu_tracker_update(&tracker, in, 0, out, TB710FU_TRACK_SLOTS), 0);
    CHECK_EQ(tb710fu_tracker_update(&tracker, in, 0, out, TB710FU_TRACK_SLOTS), 0);
    CHECK_EQ(tracker.slot[0].active, 1);            /* 3 missing = still alive */
    CHECK_EQ(tb710fu_tracker_update(&tracker, in, 0, out, TB710FU_TRACK_SLOTS), 0);
    CHECK_EQ(tracker.slot[0].active, 0);

    /* Flush lifts everything. */
    tb710fu_tracker_init(&tracker, 3199, 1999);
    CHECK_EQ(tb710fu_tracker_update(&tracker, in, 1, out, TB710FU_TRACK_SLOTS), 1);
    CHECK_EQ(tb710fu_tracker_flush(&tracker, lifted, TB710FU_TRACK_SLOTS), 1);
    CHECK_EQ(lifted[0], tracker.next_id - 1u);
    CHECK_EQ(tb710fu_tracker_update(&tracker, in, 1, out, TB710FU_TRACK_SLOTS), 1);
    CHECK_EQ(tb710fu_tracker_update(&tracker, in, 1, NULL, TB710FU_TRACK_SLOTS), -1);
}

/* =================================== HID =================================== */

static void test_cps8601(void)
{
    struct tb710fu_cps_sample sample;
    uint8_t ask[] = {0x84, 2, 1, 0, 67};
    unsigned i;
    CHECK_EQ(tb710fu_cps_hall_mask(1, 1), 0);
    CHECK_EQ(tb710fu_cps_hall_mask(0, 1), 1);
    CHECK_EQ(tb710fu_cps_hall_mask(1, 0), 2);
    CHECK_EQ(tb710fu_cps_hall_mask(0, 0), 3);
    CHECK_EQ(tb710fu_cps_hall_mask(-1, 0), -1);
    CHECK_EQ(tb710fu_cps_hall_mask(0, 2), -1);
    CHECK_EQ(tb710fu_cps_decode(0x0186, 32, ask, 5, &sample), TB710FU_CPS_UNRECOGNIZED);
    CHECK_EQ(tb710fu_cps_decode(0x8601, 0, ask, 5, &sample), TB710FU_CPS_IDLE);
    for (i = 0; i < 5; ++i)
        CHECK_EQ(tb710fu_cps_decode(0x8601, 32, ask, i, &sample), TB710FU_CPS_UNRECOGNIZED);
    for (i = 0; i <= 6; ++i) {
        ask[2] = (uint8_t)i;
        CHECK_EQ(tb710fu_cps_decode(0x8601, 32, ask, 5, &sample), TB710FU_CPS_STATUS);
        CHECK_EQ(sample.charge, i);
        CHECK_EQ(sample.percent, 67);
    }
    ask[2] = 7;
    CHECK_EQ(tb710fu_cps_decode(0x8601, 32, ask, 5, &sample), TB710FU_CPS_UNRECOGNIZED);
    ask[2] = 2;
    ask[4] = 101;
    CHECK_EQ(tb710fu_cps_decode(0x8601, 32, ask, 5, &sample), TB710FU_CPS_UNRECOGNIZED);
    ask[4] = 100;
    CHECK_EQ(tb710fu_cps_decode(0x8601, 32, ask, 5, &sample), TB710FU_CPS_STATUS);
    CHECK_EQ(sample.charge, TB710FU_CPS_FULL);
    CHECK_EQ(tb710fu_cps_decode(0x8601, 0x220, ask, 5, &sample), TB710FU_CPS_FAULT);
    CHECK_EQ(sample.percent, -1);
    CHECK_EQ(sample.charge, TB710FU_CPS_UNKNOWN);
    CHECK_EQ(tb710fu_cps_decode(0x8601, 0x420, ask, 5, &sample), TB710FU_CPS_FAULT);
    CHECK_EQ(tb710fu_cps_decode(0x8601, 0x820, ask, 5, &sample), TB710FU_CPS_FAULT);
    CHECK_EQ(tb710fu_cps_decode(0x8601, 0x60, ask, 5, &sample), TB710FU_CPS_STOP);
    ask[1] = 1;
    CHECK_EQ(tb710fu_cps_decode(0x8601, 32, ask, 2, &sample), TB710FU_CPS_IDENTITY);
    ask[1] = 3;
    CHECK_EQ(tb710fu_cps_decode(0x8601, 32, ask, 2, &sample), TB710FU_CPS_STOP);
    ask[1] = 4;
    CHECK_EQ(tb710fu_cps_decode(0x8601, 32, ask, 2, &sample), TB710FU_CPS_NOTICE);
    ask[0] = 0;
    CHECK_EQ(tb710fu_cps_decode(0x8601, 32, ask, 2, &sample), TB710FU_CPS_UNRECOGNIZED);
}

static void test_nvt_pen(void)
{
    /* The point report excludes the SPI address byte. A pen starts at byte 65. */
    uint8_t report[108] = {0};
    const uint8_t sample[14] = {
        0x01, 0x12, 0x34, 0x07, 0x89, 0x03, 0x21, 0xf6, 0x0a, 0, 0, 3, 80, 0
    };
    uint8_t hid[TB710FU_HID_PEN_BYTES];
    struct tb710fu_nvt_pen pen;
    uint8_t *p = report + 65;

    CHECK_EQ(tb710fu_nvt_pen_acquire_ms(0, 2000001, 16), 16);
    CHECK_EQ(tb710fu_nvt_pen_acquire_ms(1, 2000001, 16), 2);
    CHECK_EQ(tb710fu_nvt_pen_acquire_ms(1, 16000000, 8), 2);
    CHECK_EQ(tb710fu_nvt_pen_acquire_ms(1, 16000001, 16), 16);
    CHECK_EQ(tb710fu_nvt_pen_acquire_ms(1, 2000001, 1), 1);
    CHECK_EQ(tb710fu_nvt_pen_acquire_ms(2, 1, 16), 16);
    memcpy(p, sample, sizeof(sample));
    CHECK_EQ(tb710fu_nvt_decode_pen(report, 78u, &pen), TB710FU_NVT_ERR_PARAM);
    CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 1);
    CHECK_EQ(pen.kind, TB710FU_NVT_PEN_CONTACT);
    CHECK_EQ(pen.x, 0x1234u);
    CHECK_EQ(pen.y, 0x0789u);
    CHECK_EQ(pen.pressure, 0x321u);
    CHECK_EQ(pen.tilt_x, -10);
    CHECK_EQ(pen.tilt_y, 10);
    CHECK_EQ(tb710fu_hid_pen_report(1, 1, pen.btn1, pen.btn2, pen.x, pen.y, pen.pressure,
                                    pen.tilt_x, pen.tilt_y, hid, sizeof(hid)), sizeof(hid));
    CHECK_EQ(hid[0], TB710FU_HID_PEN_REPORT_ID);
    CHECK_EQ(hid[1], 0x37u); /* Both barrel switches, Tip, In Range and Button 1. */
    CHECK_EQ(hid[6], 0x21u);
    CHECK_EQ(hid[7], 3u);
    CHECK_EQ(hid[8], 0xf6u);
    CHECK_EQ(hid[9], 0x0au);

    /* Report 4 keeps the original five switches and the X/Y byte offsets. */
    {
        static const uint8_t switches[] = {
            0x75, 1, 0x95, 5, 0x81, 2,          /* five one-bit digitizer fields */
            0x05, 9, 0x09, 1, 0x95, 1, 0x81, 2, /* Button 1 at bit 5 */
            0x05, 1, 0x09, 0x32, 0x81, 2,      /* absolute Z at bit 6 */
            0x81, 3                            /* bit 7 constant */
        };
        static const uint8_t stroke[][3] = {
            /* range, tip, flags */
            {1, 0, 0x50}, {1, 1, 0x31}, {1, 1, 0x31}, {1, 0, 0x50}, {0, 0, 0},
            {1, 1, 0x31}, {0, 0, 0}, /* direct exit while dragging */
            {0, 1, 0x01}             /* stale Tip alone must not assert Button 1 */
        };
        unsigned i;
        CHECK_EQ(tb710fu_hid_report_bits(tb710fu_hid_pen_descriptor,
                                        tb710fu_hid_pen_descriptor_bytes, 4u), 72u);
        CHECK(contains_bytes(tb710fu_hid_pen_descriptor, tb710fu_hid_pen_descriptor_bytes,
                             switches, sizeof(switches)));
        for (i = 0; i < sizeof(stroke) / sizeof(stroke[0]); ++i) {
            const uint16_t x = (uint16_t)(0x1200u + i);
            CHECK_EQ(tb710fu_hid_pen_report(stroke[i][0], stroke[i][1], 0, 0, x, 0x789u,
                                            stroke[i][1], 0, 0, hid, sizeof(hid)), 10u);
            CHECK_EQ(hid[0], 4u);
            CHECK_EQ(hid[1], stroke[i][2]);
            CHECK_EQ(hid[2] | (hid[3] << 8), x);
            CHECK_EQ(hid[4] | (hid[5] << 8), 0x789u);
        }
    }

    /* Haptic uplink carries a 13-bit pressure sample. Test both boundaries
     * and a value in the upper half, through the HID report and descriptor. */
    {
        static const uint16_t raw[] = {4095u, 4096u, 6251u, 8191u, 65535u};
        const uint8_t maximum[] = {0x26u, 0xffu, 0x1fu};
        unsigned i;
        for (i = 0; i + sizeof(maximum) <= tb710fu_hid_pen_descriptor_bytes; ++i)
            if (!memcmp(tb710fu_hid_pen_descriptor + i, maximum, sizeof(maximum))) break;
        CHECK(i + sizeof(maximum) <= tb710fu_hid_pen_descriptor_bytes);
        for (i = 0; i < sizeof(raw) / sizeof(raw[0]); ++i) {
            uint16_t expect = raw[i] > 8191u ? 8191u : raw[i];
            p[5] = (uint8_t)(raw[i] >> 8);
            p[6] = (uint8_t)raw[i];
            CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 1);
            CHECK_EQ(pen.pressure, expect);
            CHECK_EQ(tb710fu_hid_pen_report(1, 1, 0, 0, pen.x, pen.y, raw[i], 0, 0,
                                            hid, sizeof(hid)), sizeof(hid));
            CHECK_EQ(hid[6], (uint8_t)expect);
            CHECK_EQ(hid[7], (uint8_t)(expect >> 8));
        }
    }

    p[0] = 0xf0u;
    CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 0);
    CHECK_EQ(pen.kind, TB710FU_NVT_PEN_IDENTITY);
    CHECK_EQ(pen.x, 0u);
    CHECK_EQ(pen.pressure, 0u);
    p[0] = 0x01u;
    p[5] = p[6] = p[11] = 0u;
    p[10] = 5u;
    CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 1);
    CHECK_EQ(pen.kind, TB710FU_NVT_PEN_HOVER);
    CHECK_EQ(pen.distance, 5u);
    p[7] = 127u;
    p[8] = 128u;
    CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 1);
    CHECK_EQ(pen.tilt_x, 60);
    CHECK_EQ(pen.tilt_y, -60);
    CHECK_EQ(tb710fu_hid_pen_report(1, 0, 0, 0, pen.x, pen.y, pen.pressure,
                                    pen.tilt_x, pen.tilt_y, hid, sizeof(hid)), sizeof(hid));
    CHECK_EQ(hid[1], 0x50u);
    CHECK_EQ(hid[6] | hid[7], 0);
    CHECK_EQ(hid[8], 60u);
    CHECK_EQ(hid[9], 0xc4u);
    p[10] = 0u;
    CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 1);
    CHECK_EQ(pen.kind, TB710FU_NVT_PEN_OUT_OF_RANGE);
    p[0] = 0xffu;
    CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 0);
    CHECK_EQ(pen.kind, TB710FU_NVT_PEN_ABSENT);
    p[0] = 0x02u;
    CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 0);
    CHECK_EQ(pen.kind, TB710FU_NVT_PEN_UNKNOWN);
    p[0] = 0xf1u;
    CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 0);
    CHECK_EQ(pen.kind, TB710FU_NVT_PEN_IDENTITY);
    CHECK_EQ(pen.x, 0u);
    p[0] = 0xffu;
    report[0] = 30u << 3;
    report[1] = 5u;
    report[2] = 1u;
    CHECK(!tb710fu_nvt_pen_notification(report, 2u));
    CHECK(tb710fu_nvt_pen_notification(report, sizeof(report)));
    CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 0);
    CHECK_EQ(pen.kind, TB710FU_NVT_PEN_DETECTED);
    report[2] = 2u;
    CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 0);
    CHECK_EQ(pen.kind, TB710FU_NVT_PEN_ENTERED);
    memcpy(p, sample, sizeof(sample));
    report[2] = 0u;
    CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 0);
    CHECK_EQ(pen.kind, TB710FU_NVT_PEN_OUT_OF_RANGE);
    CHECK_EQ(pen.pressure, 0u);
    report[1] = 4u;
    CHECK(!tb710fu_nvt_pen_notification(report, sizeof(report)));
    CHECK_EQ(tb710fu_nvt_decode_pen(report, sizeof(report), &pen), 1);
    CHECK_EQ(pen.kind, TB710FU_NVT_PEN_CONTACT);
}

struct pen_sink {
    unsigned count, reject;
    uint8_t accepted[8][TB710FU_HID_PEN_BYTES];
    int synthetic[8];
};

static int accept_pen(void *ctx, const uint8_t *report, int synthetic)
{
    struct pen_sink *sink = ctx;
    if (sink->reject) {
        --sink->reject;
        return 0;
    }
    if (sink->count >= 8u) return 0;
    memcpy(sink->accepted[sink->count], report, TB710FU_HID_PEN_BYTES);
    sink->synthetic[sink->count++] = synthetic;
    return 1;
}

static void pen_sample(uint8_t *report, unsigned switches, uint16_t x)
{
    (void)tb710fu_hid_pen_report(1, switches & 1u, switches & 2u, switches & 4u,
                                x, 420, switches & 1u ? 1357 : 0, -8, 5,
                                report, TB710FU_HID_PEN_BYTES);
}

static void test_pen_raw_edges(void)
{
    uint8_t buf[TB710FU_NVT_PEN_OFFSET + TB710FU_NVT_PEN_LEN] = {0};
    uint8_t *p = buf + TB710FU_NVT_PEN_OFFSET;
    static const uint16_t ends[] = { 1,64,65,128,129,256,257,512,513,8191,8192,65535 };
    struct tb710fu_nvt_pen pen;
    uint64_t last = 0, t = 10;
    p[0] = 1;
    for (unsigned i = 0; i < sizeof(ends) / sizeof(ends[0]); ++i) {
        p[5] = (uint8_t)(ends[i] >> 8);
        p[6] = (uint8_t)ends[i];
        CHECK_EQ(tb710fu_nvt_decode_pen(buf, sizeof(buf), &pen), 1);
        CHECK_EQ(pen.raw_pressure, ends[i]);
        CHECK_EQ(pen.pressure, ends[i] > 8191 ? 8191 : ends[i]);
        CHECK_EQ(tb710fu_nvt_pen_bin(pen.raw_pressure), i / 2);
        CHECK_EQ(tb710fu_nvt_pen_first(&last, ++t, pen.raw_pressure), i == 0);
    }
    CHECK(!tb710fu_nvt_pen_first(&last, t += TB710FU_NVT_PEN_TAIL_NS - 1, 12));
    CHECK(tb710fu_nvt_pen_first(&last, t += TB710FU_NVT_PEN_TAIL_NS, 12));
    CHECK(!tb710fu_nvt_pen_first(&last, ++t, 0));
    CHECK(tb710fu_nvt_pen_first(&last, ++t, 12));
    CHECK(tb710fu_nvt_pen_first(&last, t - 1, 12));
}

static void test_pen_switch_only(void)
{
    for (unsigned buttons = 0; buttons < 4; ++buttons) {
        struct tb710fu_pen_delivery state = {0};
        struct pen_sink sink = {0};
        struct tb710fu_nvt_pen pen;
        uint8_t r[TB710FU_HID_PEN_BYTES];
        uint8_t buf[TB710FU_NVT_PEN_OFFSET + TB710FU_NVT_PEN_LEN] = {0};
        uint8_t *p = buf + TB710FU_NVT_PEN_OFFSET;
        p[0] = 1;
        p[11] = (uint8_t)(0xfcu | buttons);
        p[12] = 80;
        CHECK_EQ(tb710fu_nvt_decode_pen(buf, sizeof(buf), &pen), 1);
        CHECK_EQ(pen.kind, TB710FU_NVT_PEN_OUT_OF_RANGE);
        CHECK_EQ(pen.format_id, 1);
        CHECK_EQ(pen.btn1 | (pen.btn2 << 1), buttons);
        CHECK_EQ(pen.battery, 80);
        CHECK(tb710fu_hid_pen_switches(&state, pen.btn1, pen.btn2, accept_pen, &sink));
        CHECK_EQ(sink.count, 0);
        pen_sample(r, 7, 2560);
        CHECK(tb710fu_hid_pen_deliver(&state, r, 0, accept_pen, &sink));
        for (int repeat = 0; repeat < 2; ++repeat)
            CHECK(tb710fu_hid_pen_switches(&state, pen.btn1, pen.btn2, accept_pen, &sink));
        CHECK_EQ(sink.count, 2);
        CHECK_EQ(sink.synthetic[1], 1);
        CHECK_EQ(state.last[1], 0x50u | (buttons << 1));
        CHECK_EQ(state.last[6] | state.last[7], 0);
        CHECK_EQ(memcmp(state.last + 2, r + 2, 4), 0);
        CHECK_EQ(memcmp(state.last + 8, r + 8, 2), 0);
        /* Rejected tip-up followed immediately by a second tap. */
        CHECK(tb710fu_hid_pen_deliver(&state, r, 0, accept_pen, &sink));
        sink.reject = 1;
        CHECK(!tb710fu_hid_pen_switches(&state, pen.btn1, pen.btn2, accept_pen, &sink));
        CHECK(tb710fu_hid_pen_deliver(&state, r, 0, accept_pen, &sink));
        CHECK_EQ(sink.count, 5);
        CHECK_EQ(sink.accepted[3][1], 0x50u | (buttons << 1));
        CHECK_EQ(sink.accepted[4][1], 0x37);
        p[0] = 0xff;
        CHECK_EQ(tb710fu_nvt_decode_pen(buf, sizeof(buf), &pen), 0);
        CHECK_EQ(pen.format_id, 0xff);
        CHECK_EQ(pen.btn1 | pen.btn2, 0);
    }
}

static unsigned pen_move(struct tb710fu_pen_motion *m, unsigned ms, uint16_t x,
                         unsigned pressure, int side, int interrupted)
{
    uint8_t packet[TB710FU_HID_PEN_BYTES], original[TB710FU_HID_PEN_BYTES];
    tb710fu_hid_pen_report(1, pressure != 0, side, 0, x, 111, (uint16_t)pressure, -27, 8,
                           packet, sizeof(packet));
    memcpy(original, packet, sizeof(original));
    tb710fu_hid_pen_position(m, packet, (uint64_t)ms * 1000000, interrupted, 0);
    CHECK(!memcmp(original, packet, 2) && !memcmp(original + 4, packet + 4, 6));
    CHECK_EQ(packet[6] | packet[7] << 8, (int)pressure);
    return (unsigned)(packet[2] | packet[3] << 8);
}

static void test_pen_quiet(void)
{
    /* A light start must still reach the OS trigger. A press at 410/8191
     * is followed by a burst of pressure-only changes and one real drag. */
    struct tb710fu_pen_delivery state = {0};
    struct tb710fu_pen_motion m = {0};
    uint8_t raw[TB710FU_HID_PEN_BYTES];
    tb710fu_hid_pen_report(1, 1, 0, 0, 1000, 1000, 409, 0, 0, state.last, sizeof(raw));
    tb710fu_hid_pen_report(1, 1, 0, 0, 1000, 1000, 410, 0, 0, raw, sizeof(raw));
    CHECK(!tb710fu_hid_pen_quiet(&m, &state, raw, 1000000, 5));
    tb710fu_hid_pen_position(&m, state.last, 1000000, 0, 0);
    CHECK(!tb710fu_hid_pen_quiet(&m, &state, raw, 2000000, 5));
    memcpy(state.last, raw, sizeof(raw));
    for (int ink = 0; ink < 2; ++ink) {
        m.ink = (uint8_t)ink;
        for (unsigned f = 1; f <= 8191; ++f) {
            tb710fu_hid_pen_report(1, 1, 0, 0, 1000, 1000, f, 60, -60, raw, sizeof(raw));
            CHECK_EQ(tb710fu_hid_pen_quiet(&m, &state, raw, 3000000, 5), !ink && f >= 410);
        }
    }
    m.ink = 0;
    for (int i = 0; i <= 255; ++i) {
        raw[1] = (uint8_t)i;
        CHECK_EQ(tb710fu_hid_pen_quiet(&m, &state, raw, 10000000, 5), i == 0x31);
    }
    tb710fu_hid_pen_report(1, 1, 0, 0, 1144, 1000, 8191, 0, 10, raw, sizeof(raw));
    CHECK(!tb710fu_hid_pen_quiet(&m, &state, raw, 999999, 5));
    CHECK(!tb710fu_hid_pen_quiet(&m, &state, raw, 3000000, -1));
    CHECK(!tb710fu_hid_pen_quiet(&m, &state, raw, 3000000, 75));
    state.pending_up = 1;
    CHECK(!tb710fu_hid_pen_quiet(&m, &state, raw, 3000000, 5));
    state.pending_up = 0;
    CHECK(tb710fu_hid_pen_quiet(&m, &state, raw, 181000000, 5));
    CHECK(!tb710fu_hid_pen_quiet(&m, &state, raw, 181000001, 5));
    CHECK_EQ(state.last[6] | state.last[7] << 8, 410);
    raw[4] += 1;
    CHECK(!tb710fu_hid_pen_quiet(&m, &state, raw, 3000000, 5));
    CHECK_EQ(tb710fu_hid_pen_position(&m, raw, 3000000, 0, 0), TB_PEN_MOVED);
    raw[4] -= 1;
    CHECK(!tb710fu_hid_pen_quiet(&m, &state, raw, 4000000, 5));
}

static void test_pen_motion(void)
{
    struct tb710fu_pen_motion m = {0};
    /* A repeated tap at exactly the same location still changes Z on
     * each landing. There is no X/Y nudge, pressure boost or extra press. */
    const unsigned still[] = {0, 1312, 1700, 0, 0, 1330, 1650, 0};
    for (unsigned i = 0; i < sizeof(still) / sizeof(still[0]); ++i) {
        uint8_t wire[TB710FU_HID_PEN_BYTES];
        CHECK_EQ(tb710fu_hid_pen_report(1, still[i] != 0, 0, 0, 1120, 3456, (uint16_t)still[i],
                                       5, -7, wire, sizeof(wire)), 10);
        tb710fu_hid_pen_position(&m, wire, (1ull + 40ull * i) * 1000000, 0, 0);
        CHECK_EQ(wire[1], still[i] ? 0x31u : 0x50u);
        CHECK_EQ(wire[2] | (wire[3] << 8), 1120);
        CHECK_EQ(wire[4] | (wire[5] << 8), 3456);
        CHECK_EQ(wire[6] | (wire[7] << 8), still[i]);
        CHECK_EQ(wire[8], 5);
        CHECK_EQ(wire[9], 249);
    }
    memset(&m, 0, sizeof(m));
    CHECK_EQ(pen_move(&m, 1, 1220, 0, 0, 0), 1220);
    CHECK_EQ(pen_move(&m, 2, 1234, 1, 0, 0), 1234);
    CHECK_EQ(pen_move(&m, 32, 4000, 0, 0, 0), 1234); /* lift, not hover motion */
    CHECK_EQ(pen_move(&m, 46, 1272, 0, 0, 0), 1234);
    CHECK_EQ(pen_move(&m, 132, 1300, 20, 0, 0), 1234);
    CHECK_EQ(pen_move(&m, 155, 1290, 2553, 0, 0), 1234);
    CHECK_EQ(pen_move(&m, 176, 1632, 0, 0, 0), 1234);
    CHECK_EQ(pen_move(&m, 177, 1632, 0, 0, 0), 1632);
    CHECK(!m.held && !m.pressed_ns);
    for (int reason = 0; reason < 8; ++reason) {
        memset(&m, 0, sizeof(m));
        pen_move(&m, 300, 1000, 7, reason == 0, 0);
        if (reason == 1) pen_move(&m, 330, 1145, 20, 0, 0); /* drag */
        pen_move(&m, reason == 2 ? 481 : 370, 1130, 0, 0, reason == 3);
        if (reason == 4) pen_move(&m, 385, 1417, 0, 0, 0);
        CHECK_EQ(pen_move(&m, reason == 5 ? 299 : reason == 6 ? 801 : 500,
                          1040, 128, reason == 7, 0), 1040);
    }
    memset(&m, 0, sizeof(m));
    pen_move(&m, 1, 1200, 17, 0, 0);
    pen_move(&m, 91, 0, 0, 0, 0);
    CHECK_EQ(pen_move(&m, 150, 1270, 15, 0, 0), 1200);
    CHECK_EQ(pen_move(&m, 151, 1415, 500, 0, 0), 1346);
    for (unsigned p = 1; p <= 8191; ++p)
        CHECK_EQ(pen_move(&m, 151 + p, (uint16_t)p, p, 0, 0), p);
    CHECK_EQ(pen_move(&m, 8400, 12345, 0, 0, 0), 8191);

    /* The earlier release moved the first tap > 2 pt in most measured
     * pairs. Both press edges and the intervening hover now stay put. */
    for (unsigned delta = 288; delta <= 289; ++delta) {
        memset(&m, 0, sizeof(m));
        pen_move(&m, 1, 1000, 31, 0, 0);
        CHECK_EQ(pen_move(&m, 20, 1144, 700, 0, 0), 1000);
        CHECK_EQ(pen_move(&m, 60, 1065, 0, 0, 0), 1000);
        CHECK_EQ(pen_move(&m, 72, 1416, 0, 0, 0), 1000);
        CHECK_EQ(pen_move(&m, 501, 1000 + delta, 100, 0, 0), delta == 288 ? 1000 : 1289);
        CHECK_EQ(pen_move(&m, 530, 1000 + delta + 145, 300, 0, 0), delta == 288 ? 1146 : 1434);
        CHECK_EQ(pen_move(&m, 542, 1000 + delta, 200, 0, 0), delta == 288 ? 1000 : 1289);
    }

    /* Never turn a return drag into a jump away from the target. */
    for (int sign = -1; sign <= 1; sign += 2) {
        memset(&m, 0, sizeof(m));
        pen_move(&m, 1, 1000, 7, 0, 0);
        pen_move(&m, 40, 1023, 0, 0, 0);
        const int origin = 1000 + sign * 288;
        int previous = (int)pen_move(&m, 160, origin, 9, 0, 0);
        for (int d = 145; d <= 769; ++d) {
            const int raw = origin - sign * d;
            int next = (int)pen_move(&m, 161 + d, raw, 555, 0, 0);
            CHECK((next - previous) * sign <= 0);
            if (d >= 768) CHECK_EQ(next, raw);
            previous = next;
        }
        CHECK_EQ(pen_move(&m, 932, origin, 123, 0, 0), origin);
    }

    /* Check the two-dimensional distance and mode latch at the screen edge.
     * Side switches, tilt and pressure survive every coordinate decision. */
    for (int ink = 0; ink <= 1; ++ink) {
        memset(&m, 0, sizeof(m));
        for (unsigned i = 0; i < 4; ++i) {
            uint8_t wire[TB710FU_HID_PEN_BYTES];
            const unsigned rawX = 32000 - i * 10, rawY = 20000 - i * 9;
            tb710fu_hid_pen_report(1, 1, 0, 0, rawX, rawY, 8191 - i, -60, 60, wire, sizeof(wire));
            CHECK_EQ(tb710fu_hid_pen_position(&m, wire, (1ull+i)*1000000, 0, i ? !ink : ink), TB_PEN_NONE);
            CHECK_EQ(wire[2] | wire[3] << 8, ink ? rawX : 32000u);
            CHECK_EQ(wire[4] | wire[5] << 8, ink ? rawY : 20000u);
            CHECK_EQ(wire[6] | wire[7] << 8, 8191u-i);
            CHECK_EQ(wire[1], 0x31u);
            CHECK_EQ(wire[8], 196);
            CHECK_EQ(wire[9], 60);
        }
        uint8_t wire[TB710FU_HID_PEN_BYTES];
        tb710fu_hid_pen_report(1, 1, 0, 0, 31898, 19898, 12, 0, 0, wire, sizeof(wire));
        CHECK_EQ(tb710fu_hid_pen_position(&m, wire, 6000000, 0, ink), ink ? TB_PEN_NONE : TB_PEN_MOVED);
        CHECK_EQ(wire[2] | wire[3] << 8, 31898);
        CHECK_EQ(wire[4] | wire[5] << 8, 19898);
    }
    memset(&m, 0, sizeof(m));
    CHECK_EQ(pen_move(&m, 1, 1000, 12, 0, 0), 1000);
    CHECK_EQ(pen_move(&m, 181, 1032, 8191, 0, 0), 1000);
    CHECK_EQ(pen_move(&m, 182, 1033, 7999, 0, 0), 1033);
    CHECK_EQ(pen_move(&m, 183, 1034, 7998, 0, 0), 1034);
    CHECK_EQ(pen_move(&m, 184, 1001, 0, 0, 0), 1034);
    CHECK_EQ(pen_move(&m, 200, 1010, 700, 0, 0), 1010);

    /* Synthetic positions and the duration/pressure bounds measured with
     * the Pro. Two independent releases even with a large hover jump. */
    const unsigned durations[] = {25, 67, 100, 158};
    const unsigned peaks[] = {2923, 5111, 2151, 2491};
    for (unsigned i = 0; i < 4; ++i) {
        memset(&m, 0, sizeof(m));
        unsigned t = 1;
        for (unsigned n = 0; n < 2; ++n) {
            const uint16_t x = (uint16_t)(1000 + 65 * n);
            CHECK_EQ(pen_move(&m, t, x, 4, 0, 0), 1000);
            CHECK_EQ(m.held, 1);
            CHECK_EQ(pen_move(&m, t + 9, x, peaks[i], 0, 0), 1000);
            t += durations[i];
            CHECK_EQ(pen_move(&m, t, x + 220, 0, 0, 0), 1000);
            CHECK_EQ(m.held, 0);
            t += (i & 1) ? 175 : 142;
        }
        CHECK(!m.pressed_ns);
    }
}

static void test_pen_switches(void)
{
    uint8_t held[TB710FU_HID_PEN_BYTES], missed[TB710FU_HID_PEN_BYTES];
    /* A rejected up followed by an identical re-press must produce two edges.
     * A rejected motion or press alone must never create a click. */
    for (unsigned before = 0; before < 8; ++before) {
        for (unsigned during = 0; during < 8; ++during) {
            struct tb710fu_pen_delivery state = {0};
            struct pen_sink sink = {0};
            pen_sample(held, before, 1234);
            pen_sample(missed, during, 1235);
            CHECK_EQ(tb710fu_hid_pen_deliver(&state, held, 0, accept_pen, &sink), 1);
            sink.reject = 1;
            CHECK_EQ(tb710fu_hid_pen_deliver(&state, missed, 0, accept_pen, &sink), 0);
            CHECK_EQ(tb710fu_hid_pen_deliver(&state, held, 0, accept_pen, &sink), 1);
            if (before & ~during) {
                uint8_t expected[TB710FU_HID_PEN_BYTES];
                pen_sample(expected, before & during, 1234);
                CHECK_EQ(sink.count, 3);
                CHECK_EQ(sink.synthetic[1], 1);
                CHECK_EQ(memcmp(sink.accepted[1], expected, sizeof(expected)), 0);
                CHECK_EQ(sink.synthetic[2], 0);
                CHECK_EQ(memcmp(sink.accepted[2], held, sizeof(held)), 0);
            } else {
                CHECK_EQ(sink.count, 1);
            }
        }
    }
    /* Two failures remove different barrel switches while the tip stays down. */
    struct tb710fu_pen_delivery state = {0};
    struct pen_sink sink = {0};
    pen_sample(held, 7, 4321);
    CHECK_EQ(tb710fu_hid_pen_deliver(&state, held, 0, accept_pen, &sink), 1);
    sink.reject = 2;
    pen_sample(missed, 5, 4322);
    CHECK_EQ(tb710fu_hid_pen_deliver(&state, missed, 0, accept_pen, &sink), 0);
    pen_sample(missed, 3, 4323);
    CHECK_EQ(tb710fu_hid_pen_deliver(&state, missed, 0, accept_pen, &sink), 0);
    CHECK_EQ(tb710fu_hid_pen_deliver(&state, held, 0, accept_pen, &sink), 1);
    CHECK_EQ(sink.count, 3);
    CHECK_EQ(sink.accepted[1][1], 0x31); /* tip + range + primary */
    /* A real hover can complete all outstanding releases in one write. */
    sink.reject = 1;
    pen_sample(missed, 0, 4324);
    CHECK_EQ(tb710fu_hid_pen_deliver(&state, missed, 0, accept_pen, &sink), 0);
    CHECK_EQ(tb710fu_hid_pen_deliver(&state, missed, 0, accept_pen, &sink), 1);
    CHECK_EQ(sink.count, 4);
    CHECK_EQ(sink.synthetic[3], 0);
    CHECK_EQ(sink.accepted[3][1], 0x50);
    /* The normal screen-off release and leave sequence takes precedence.
     * Re-entering at the previous location must not replay a stale release. */
    CHECK_EQ(tb710fu_hid_pen_deliver(&state, held, 0, accept_pen, &sink), 1);
    sink.reject = 1;
    CHECK_EQ(tb710fu_hid_pen_deliver(&state, missed, 0, accept_pen, &sink), 0);
    (void)tb710fu_hid_pen_report(1, 0, 0, 0, 4321, 420, 0, 0, 0, missed, sizeof(missed));
    CHECK_EQ(tb710fu_hid_pen_deliver(&state, missed, 1, accept_pen, &sink), 1);
    missed[1] = 0;
    CHECK_EQ(tb710fu_hid_pen_deliver(&state, missed, 1, accept_pen, &sink), 1);
    CHECK_EQ(tb710fu_hid_pen_deliver(&state, held, 0, accept_pen, &sink), 1);
    CHECK_EQ(sink.count, 8);
    CHECK_EQ(sink.accepted[5][1], 0x50);
    CHECK_EQ(sink.accepted[6][1], 0);
    CHECK_EQ(sink.accepted[7][1], 0x37);
}

static void test_touch_slots(void)
{
    /* Exercise every count and destination alignment, including a stale
     * report buffer with a larger caller-provided capacity. */
    uint8_t buf[TB710FU_HID_TOUCH_BYTES + 16u];
    struct tb710fu_hid_contact points[TB710FU_HID_TOUCH_MAX_CONTACTS];
    unsigned n, i, r;
    for (r = 0u; r < 8u; ++r) {
        for (i = 0u; i < TB710FU_HID_TOUCH_MAX_CONTACTS; ++i) {
            points[i].id = (uint8_t)(i == r ? 0u : 255u - i);
            points[i].active = (int)((i + r) % 3u) - 1;
            points[i].x = (uint16_t)(i * 7193u + r * 257u);
            points[i].y = (uint16_t)(65535u - points[i].x);
        }
        for (n = 0u; n <= TB710FU_HID_TOUCH_MAX_CONTACTS; ++n) {
            uint8_t *report = buf + r;
            const unsigned capacity = TB710FU_HID_TOUCH_BYTES + 4u;
            memset(buf, 0xabu, sizeof buf);
            CHECK_EQ(tb710fu_hid_touch_report(n ? points : NULL, n, report, capacity),
                     TB710FU_HID_TOUCH_BYTES);
            CHECK_EQ(report[0], 3u);
            CHECK_EQ(report[61], n);
            for (i = 0u; i < n; ++i) {
                const struct tb710fu_hid_contact *p = &points[i];
                const uint8_t *b = report + 1u + 6u * i;
                const int empty = !p->id && !p->active;
                const unsigned flags = empty || p->active < 0 ? 0u : p->active ? 3u : 2u;
                CHECK_EQ(b[0], flags);
                CHECK_EQ(b[1], p->id);
                CHECK_EQ(b[2] + 256u*b[3], empty ? 0u : p->x > 32767u ? 32767u : p->x);
                CHECK_EQ(b[4] + 256u*b[5], empty ? 0u : p->y > 32767u ? 32767u : p->y);
            }
            for (i = 0; i < sizeof buf; ++i) {
                if (i < r || i >= r + capacity) CHECK_EQ(buf[i], 0xabu);
                else if (i > r + 6u*n && i != r + 61u) CHECK_EQ(buf[i], 0u);
            }
        }
    }
    memset(buf, 0xa5, sizeof buf);
    CHECK_EQ(tb710fu_hid_touch_report(points, 11u, buf, sizeof buf), 0u);
    CHECK_EQ(tb710fu_hid_touch_report(points, 1u, NULL, sizeof buf), 0u);
    CHECK_EQ(tb710fu_hid_touch_report(points, 1u, buf, 61u), 0u);
    for (i = 0u; i < sizeof buf; ++i) CHECK_EQ(buf[i], 0xa5u);
}

static void test_hid(void)
{
    struct tb710fu_hid_contact contacts[TB710FU_HID_TOUCH_MAX_CONTACTS];
    uint8_t report[TB710FU_HID_TOUCH_BYTES];
    uint8_t keys[TB710FU_HID_KEY_BYTES];
    unsigned length;
    int i;

    CHECK_EQ(tb710fu_hid_report_bits(tb710fu_hid_touch_descriptor,
                                    tb710fu_hid_touch_descriptor_bytes,
                                    TB710FU_HID_TOUCH_REPORT_ID),
             TB710FU_HID_TOUCH_PAYLOAD_BYTES * 8u);
    CHECK_EQ(tb710fu_hid_report_bits(tb710fu_hid_keys_descriptor,
                                     tb710fu_hid_keys_descriptor_bytes, 0u),
             TB710FU_HID_KEY_BYTES * 8u);
    {
        static const uint8_t touch_application[] = {0x05u, 0x0du, 0x09u, 0x04u, 0xa1u, 0x01u, 0x85u, 0x03u};
        static const uint8_t touch_valid_usage[] = {0x09u, 0x47u, 0x81u, 0x02u};
        static const uint8_t key_application[] = {0x05u, 0x01u, 0x09u, 0x06u, 0xa1u, 0x01u};
        static const uint8_t consumer_collection[] = {0x05u, 0x0cu, 0x09u, 0x01u, 0xa1u, 0x02u};
        static const uint8_t consumer_usages[] = {0x09u, 0x30u, 0x09u, 0xe9u, 0x09u, 0xeau};

        CHECK(contains_bytes(tb710fu_hid_touch_descriptor, tb710fu_hid_touch_descriptor_bytes,
                             touch_application, sizeof(touch_application)));
        CHECK(contains_bytes(tb710fu_hid_touch_descriptor, tb710fu_hid_touch_descriptor_bytes,
                             touch_valid_usage, sizeof(touch_valid_usage)));
        CHECK(contains_bytes(tb710fu_hid_keys_descriptor, tb710fu_hid_keys_descriptor_bytes,
                             key_application, sizeof(key_application)));
        CHECK(contains_bytes(tb710fu_hid_keys_descriptor, tb710fu_hid_keys_descriptor_bytes,
                             consumer_collection, sizeof(consumer_collection)));
        CHECK(contains_bytes(tb710fu_hid_keys_descriptor, tb710fu_hid_keys_descriptor_bytes,
                             consumer_usages, sizeof(consumer_usages)));
    }
    CHECK_EQ(tb710fu_hid_report_bits(tb710fu_hid_keys_descriptor, 4u, 0u), 0u);

    /* Every finger collection declares normalized 0..32767 logical maxima. */
    {
        const uint8_t norm_max[3] = {0x26u, 0xFFu, 0x7Fu};
        unsigned found_max = 0u;

        for (i = 0; i + 3 <= (int)tb710fu_hid_touch_descriptor_bytes; ++i) {
            if (memcmp(&tb710fu_hid_touch_descriptor[i], norm_max, 3u) == 0) found_max++;
        }
        CHECK_EQ(found_max, TB710FU_HID_TOUCH_MAX_CONTACTS);
    }

    for (i = 0; i < (int)TB710FU_HID_TOUCH_MAX_CONTACTS; ++i) {
        contacts[i].id = 0u;
        contacts[i].active = 0;
        contacts[i].x = 0u;
        contacts[i].y = 0u;
    }
    contacts[0].id = 3u;
    contacts[0].active = 1;
    contacts[0].x = 1234u;
    contacts[0].y = 567u;
    contacts[1].id = 4u;
    contacts[1].active = 1;
    contacts[1].x = 32767u;
    contacts[1].y = 16384u;
    length = tb710fu_hid_touch_report(contacts, 2u, report, sizeof(report));
    CHECK_EQ(length, TB710FU_HID_TOUCH_BYTES);
    CHECK_EQ(report[0], TB710FU_HID_TOUCH_REPORT_ID);
    CHECK_EQ(report[1], 0x03u);   /* finger 0: TipSwitch + TouchValid */
    CHECK_EQ(report[2], 3u);      /* finger 0: Contact ID */
    CHECK_EQ(report[3], 0xD2u);
    CHECK_EQ(report[4], 0x04u);
    CHECK_EQ(report[5], 0x37u);
    CHECK_EQ(report[6], 0x02u);
    CHECK_EQ(report[7], 0x03u);   /* finger 1: TipSwitch + TouchValid */
    CHECK_EQ(report[8], 4u);      /* finger 1: Contact ID */
    CHECK_EQ(report[9], 0xFFu);   /* X = 32767 */
    CHECK_EQ(report[10], 0x7Fu);
    CHECK_EQ(report[11], 0x00u);  /* Y = 16384 */
    CHECK_EQ(report[12], 0x40u);
    for (i = 13; i < (int)TB710FU_HID_TOUCH_BYTES - 1; ++i) CHECK_EQ(report[i], 0u);
    CHECK_EQ(report[TB710FU_HID_TOUCH_BYTES - 1u], 2u); /* trailing Contact Count */

    /* Explicit tip-up contact (active=0 with non-zero ID) emits TouchValid=1, Tip=0 (0x02). */
    contacts[0].active = 0;
    length = tb710fu_hid_touch_report(contacts, 1u, report, sizeof(report));
    CHECK_EQ(length, TB710FU_HID_TOUCH_BYTES);
    CHECK_EQ(report[1], 0x02u);
    CHECK_EQ(report[2], 3u);
    CHECK_EQ(report[TB710FU_HID_TOUCH_BYTES - 1u], 1u);

    CHECK_EQ(tb710fu_hid_touch_report(contacts, 2u, report, TB710FU_HID_TOUCH_BYTES - 1u), 0u);
    CHECK_EQ(tb710fu_hid_touch_report(NULL, 1u, report, sizeof(report)), 0u);
    /* An empty frame is a valid all-lifted report, not an error. */
    CHECK_EQ(tb710fu_hid_touch_report(NULL, 0u, report, sizeof(report)), TB710FU_HID_TOUCH_BYTES);
    CHECK_EQ(report[0], TB710FU_HID_TOUCH_REPORT_ID);
    CHECK_EQ(report[TB710FU_HID_TOUCH_BYTES - 1u], 0u);

    CHECK_EQ(tb710fu_hid_key_report(0u, keys, sizeof(keys)), 1u);
    CHECK_EQ(keys[0], 0u);
    CHECK_EQ(tb710fu_hid_key_report(TB710FU_HID_KEY_POWER | TB710FU_HID_KEY_VOLUME_DOWN, keys,
                                    sizeof(keys)), 1u);
    CHECK_EQ(keys[0], 0x05u);
    CHECK_EQ(tb710fu_hid_key_report(TB710FU_HID_KEY_POWER, keys, 0u), 0u);

    {
        uint8_t ptr[TB710FU_HID_POINTER_BYTES];
        CHECK_EQ(tb710fu_hid_report_bits(tb710fu_hid_pointer_descriptor,
                                         tb710fu_hid_pointer_descriptor_bytes, 0u),
                 TB710FU_HID_POINTER_BYTES * 8u);
        CHECK_EQ(tb710fu_hid_pointer_report(1, 16384u, 32767u, ptr, sizeof(ptr)),
                 TB710FU_HID_POINTER_BYTES);
        CHECK_EQ(ptr[0], 1u);
        CHECK_EQ(ptr[1], 0x00u);
        CHECK_EQ(ptr[2], 0x40u);
        CHECK_EQ(ptr[3], 0xFFu);
        CHECK_EQ(ptr[4], 0x7Fu);
        CHECK_EQ(tb710fu_hid_pointer_report(0, 0u, 0u, ptr, 4u), 0u);
    }
}

/* ============================== boot arguments ============================= */

static void test_input_bootargs(void)
{
    struct tb710fu_input_options options;
    const char *error = NULL;
    int applied;

    applied = tb710fu_input_bootargs("tb710fu-touch=3 tb710fu-keys=1", &options, &error);
    CHECK_EQ(applied, 2);
    CHECK_EQ(options.touch_stage, TB710FU_TOUCH_FULL);
    CHECK_EQ(options.keys_stage, TB710FU_KEYS_ON);
    CHECK(error == NULL);

    applied = tb710fu_input_bootargs("tb710fu-touch=3 ", &options, &error);
    CHECK_EQ(applied, 1);
    CHECK_EQ(options.touch_stage, TB710FU_TOUCH_FULL);
    CHECK(error == NULL);

    applied = tb710fu_input_bootargs("other=7 tb710fu-touch=2 tb710fu-touch=3", &options, &error);
    CHECK_EQ(applied, 2);
    CHECK_EQ(options.touch_stage, TB710FU_TOUCH_FULL);
    CHECK_EQ(options.keys_stage, TB710FU_KEYS_OFF);
    CHECK(error == NULL);

    applied = tb710fu_input_bootargs("tb710fu-touch=4 tb710fu-keys=2", &options, &error);
    CHECK_EQ(applied, 2);
    CHECK_EQ(options.touch_stage, TB710FU_TOUCH_OFF);
    CHECK_EQ(options.keys_stage, TB710FU_KEYS_OFF);
    CHECK(error != NULL);

    applied = tb710fu_input_bootargs("tb710fu-input-frames=123 tb710fu-input-verbose=1 "
                                     "tb710fu-touch-fuse=1 tb710fu-touch-irq=0",
                                     &options, &error);
    CHECK_EQ(applied, 4);
    CHECK_EQ(options.frame_limit, 123);
    CHECK_EQ(options.verbose, 1);
    CHECK_EQ(options.fuse_probe, 1);
    CHECK_EQ(options.use_irq, 0);
    CHECK(error == NULL);

    applied = tb710fu_input_bootargs("tb710fu-input-frames=1234567890123456", &options, &error);
    CHECK_EQ(applied, 1);
    CHECK_EQ(options.frame_limit, 0);
    CHECK(error != NULL);

    applied = tb710fu_input_bootargs("   ", &options, &error);
    CHECK_EQ(applied, 0);
    CHECK_EQ(options.touch_stage, TB710FU_TOUCH_OFF);
    CHECK(error == NULL);
}

/* ================================ SPMI + keys =============================== */

struct spmi_plane {
    uint32_t words[0x4000];
    uint8_t data[32][256];
};

static uint32_t spmi_read32(void *ctx, void *window, uint32_t offset)
{
    struct spmi_plane *plane = (struct spmi_plane *)window;

    (void)ctx;
    if (offset / 4u >= sizeof(plane->words) / sizeof(plane->words[0])) return 0u;
    return plane->words[offset / 4u];
}

static void spmi_write32(void *ctx, void *window, uint32_t offset, uint32_t value)
{
    struct spmi_plane *plane = (struct spmi_plane *)window;

    (void)ctx;
    if (offset / 4u >= sizeof(plane->words) / sizeof(plane->words[0])) return;
    plane->words[offset / 4u] = value;
    /* A write to a channel's command register runs the observer read: the
     * model answers it immediately from the per-APID data table. */
    if ((offset % TB710FU_SPMI_OBS_APID_STRIDE) == TB710FU_SPMI_CMD) {
        const unsigned apid = offset / TB710FU_SPMI_OBS_APID_STRIDE;
        const unsigned reg = (unsigned)((value >> 4) & 0xFFu);

        if (apid < 32u) {
            plane->words[(offset + TB710FU_SPMI_STATUS) / 4u] = TB710FU_SPMI_STATUS_DONE;
            plane->words[(offset + TB710FU_SPMI_RDATA0) / 4u] = plane->data[apid][reg];
        }
    }
}

static void test_spmi_and_keys(void)
{
    static struct spmi_plane core_plane;
    static struct spmi_plane obs_plane;
    static struct spmi_plane cnfg_plane;
    struct tb710fu_spmi spmi;
    struct tb710fu_keys keys;
    struct tb710fu_key_filter filter;
    uint8_t pressed;
    uint8_t value;
    unsigned i;

    memset(&core_plane, 0, sizeof(core_plane));
    memset(&obs_plane, 0, sizeof(obs_plane));
    memset(&cnfg_plane, 0, sizeof(cnfg_plane));

    /* Arbiter v7: version, APID table, and one mapping per key peripheral. */
    core_plane.words[0] = TB710FU_SPMI_VERSION_V7_MIN;
    core_plane.words[TB710FU_SPMI_FEATURES / 4u] = 32u;
    for (i = 0; i < 32u; ++i) {
        core_plane.words[(TB710FU_SPMI_APID_MAP / 4u) + i] = 0u;
        cnfg_plane.words[(TB710FU_SPMI_CNFG_OWNER / 4u) + i] = 0u;
    }
    core_plane.words[(TB710FU_SPMI_APID_MAP / 4u) + 5u] = 0x013u << 8;
    core_plane.words[(TB710FU_SPMI_APID_MAP / 4u) + 9u] = 0x18Du << 8;
    cnfg_plane.words[(TB710FU_SPMI_CNFG_OWNER / 4u) + 5u] = 0u;
    cnfg_plane.words[(TB710FU_SPMI_CNFG_OWNER / 4u) + 9u] = 1u;

    obs_plane.data[5][TB710FU_PON_RT_STS] = 0xC0u;             /* power + volume down */
    obs_plane.data[9][TB710FU_PM_GPIO_RT_STS] = 0x00u;         /* active-low: volume up */

    memset(&spmi, 0, sizeof(spmi));
    spmi.core = &core_plane;
    spmi.obs = &obs_plane;
    spmi.cnfg = &cnfg_plane;
    spmi.ee = 0u;
    spmi.read32 = spmi_read32;
    spmi.write32 = spmi_write32;
    spmi.barrier = NULL;

    CHECK_EQ(tb710fu_keys_open(&spmi, &keys), 0);
    CHECK_EQ(keys.pon_apid, 5);
    CHECK_EQ(keys.gpio_apid, 9);
    CHECK_EQ(keys.have_gpio, 1);

    CHECK_EQ(tb710fu_spmi_read8(&spmi, 5, TB710FU_PON_RT_STS, &value), 0);
    CHECK_EQ(value, 0xC0u);
    CHECK_EQ(tb710fu_spmi_read8(&spmi, 9, TB710FU_PM_GPIO_RT_STS, &value), 0);
    CHECK_EQ(value, 0x00u);
    CHECK_EQ(tb710fu_spmi_read8(&spmi, 33, 0u, &value), 4);
    CHECK_EQ(tb710fu_spmi_read8(&spmi, -1, 0u, &value), 4);

    /* An unknown PPID is reported, not guessed. */
    {
        int apid = -7;

        CHECK_EQ(tb710fu_spmi_find_apid(&spmi, 0x777u, &apid), 3);
        CHECK_EQ(apid, -1);
    }

    CHECK_EQ(tb710fu_keys_sample(&spmi, &keys, &pressed), 0);
    CHECK_EQ(pressed, TB710FU_KEY_SAMPLE_POWER | TB710FU_KEY_SAMPLE_VOLUME_DOWN |
                      TB710FU_KEY_SAMPLE_VOLUME_UP);
    CHECK_EQ(tb710fu_keys_hid_bits(pressed),
             TB710FU_HID_KEY_POWER | TB710FU_HID_KEY_VOLUME_DOWN | TB710FU_HID_KEY_VOLUME_UP);

    /* Debounce: one sample is not a key, two identical samples are. */
    tb710fu_key_filter_reset(&filter);
    CHECK_EQ(tb710fu_key_filter_step(&filter, TB710FU_KEY_SAMPLE_POWER, 0u, 0u), 0u);
    CHECK_EQ(tb710fu_key_filter_step(&filter, TB710FU_KEY_SAMPLE_POWER, 0u, 0u),
             TB710FU_KEY_SAMPLE_POWER);
    CHECK_EQ(tb710fu_key_filter_step(&filter, 0u, 0u, 0u), 0u);
    CHECK_EQ(tb710fu_key_filter_step(&filter, 0u, 0u, 0u), 0u);
    CHECK_EQ(filter.stable, 0u);

    /* Volume repeats after the delay; the power key never repeats. */
    tb710fu_key_filter_reset(&filter);
    tb710fu_key_filter_step(&filter, TB710FU_KEY_SAMPLE_VOLUME_UP, 3u, 2u);
    CHECK_EQ(tb710fu_key_filter_step(&filter, TB710FU_KEY_SAMPLE_VOLUME_UP, 3u, 2u),
             TB710FU_KEY_SAMPLE_VOLUME_UP);
    CHECK_EQ(tb710fu_key_filter_step(&filter, TB710FU_KEY_SAMPLE_VOLUME_UP, 3u, 2u), 0u);
    CHECK_EQ(tb710fu_key_filter_step(&filter, TB710FU_KEY_SAMPLE_VOLUME_UP, 3u, 2u), 0u);
    CHECK_EQ(tb710fu_key_filter_step(&filter, TB710FU_KEY_SAMPLE_VOLUME_UP, 3u, 2u),
             TB710FU_KEY_SAMPLE_VOLUME_UP);
    CHECK_EQ(tb710fu_key_filter_step(&filter, TB710FU_KEY_SAMPLE_VOLUME_UP, 3u, 2u), 0u);
    CHECK_EQ(tb710fu_key_filter_step(&filter, TB710FU_KEY_SAMPLE_VOLUME_UP, 3u, 2u),
             TB710FU_KEY_SAMPLE_VOLUME_UP);

    tb710fu_key_filter_reset(&filter);
    tb710fu_key_filter_step(&filter, TB710FU_KEY_SAMPLE_POWER, 3u, 2u);
    tb710fu_key_filter_step(&filter, TB710FU_KEY_SAMPLE_POWER, 3u, 2u);
    for (i = 0; i < 8u; ++i)
        CHECK_EQ(tb710fu_key_filter_step(&filter, TB710FU_KEY_SAMPLE_POWER, 3u, 2u), 0u);

    /* A missing PON peripheral is a refused key device, not a phantom key. */
    core_plane.words[(TB710FU_SPMI_APID_MAP / 4u) + 5u] = 0u;
    CHECK_EQ(tb710fu_keys_open(&spmi, &keys), 3);
    CHECK_EQ(tb710fu_keys_sample(&spmi, &keys, &pressed), 4);

    /* An SPMI plane that is not v7 is refused whole. */
    core_plane.words[0] = 0x50000000u;
    {
        int apid = 0;

        CHECK_EQ(tb710fu_spmi_find_apid(&spmi, 0x013u, &apid), 1);
        CHECK_EQ(tb710fu_spmi_read8(&spmi, 0, 0x10u, &value), 4);
    }
}

/* ================================ firmware ================================= */

static void fw_put32(uint8_t *image, size_t offset, uint32_t value)
{
    image[offset] = (uint8_t)(value & 0xFF);
    image[offset + 1u] = (uint8_t)((value >> 8) & 0xFF);
    image[offset + 2u] = (uint8_t)((value >> 16) & 0xFF);
    image[offset + 3u] = (uint8_t)((value >> 24) & 0xFF);
}

static void test_firmware(void)
{
    static uint8_t image[0x40000];
    struct tb710fu_nvt_firmware firmware;
    uint32_t crc;
    unsigned i;

    memset(image, 0, sizeof(image));
    for (i = 0; i < sizeof(image); ++i) image[i] = (uint8_t)(i * 7u + 3u);
    fw_put32(image, 0x00u, 0x200u);      /* ILM file offset */
    fw_put32(image, 0x04u, 0x00000000u); /* ILM SRAM */
    fw_put32(image, 0x08u, 0x1000u);     /* ILM bytes */
    fw_put32(image, 0x0Cu, 0x1200u);     /* DLM file offset */
    fw_put32(image, 0x10u, 0x00100000u); /* DLM SRAM */
    fw_put32(image, 0x14u, 0x800u);      /* DLM bytes */
    fw_put32(image, 0x18u, 0xF97BA55Au); /* stored ILM word, only recorded */
    crc = tb710fu_nvt_firmware_crc32(image + 0x1200u, 0x800u);
    fw_put32(image, 0x1Cu, crc);

    CHECK_EQ(tb710fu_nvt_firmware_parse(image, sizeof(image), &firmware), TB710FU_NVT_OK);
    CHECK_EQ(firmware.ilm_address, 0x200u);
    CHECK_EQ(firmware.ilm_bytes, 0x1000u);
    CHECK_EQ(firmware.dlm_address, 0x1200u);
    CHECK_EQ(firmware.dlm_bytes, 0x800u);
    CHECK_EQ(firmware.dlm_sram, 0x00100000u);
    CHECK_EQ(firmware.ilm_checksum, 0xF97BA55Au);
    CHECK_EQ(firmware.dlm_crc_valid, 1);
    CHECK_EQ(firmware.image_bytes, (uint32_t)sizeof(image));

    /* One byte in the DLM payload breaks the stored checksum, and the parser
     * says so instead of claiming the image is good. */
    image[0x1200u] ^= 0xFFu;
    CHECK_EQ(tb710fu_nvt_firmware_parse(image, sizeof(image), &firmware), TB710FU_NVT_OK);
    CHECK_EQ(firmware.dlm_crc_valid, 0);
    image[0x1200u] ^= 0xFFu;

    /* A region that runs past the file is refused. */
    fw_put32(image, 0x08u, 0x80000u);
    CHECK_EQ(tb710fu_nvt_firmware_parse(image, sizeof(image), &firmware), TB710FU_NVT_ERR_FW);
    fw_put32(image, 0x08u, 0x1000u);
    fw_put32(image, 0x14u, 0x40000u);
    CHECK_EQ(tb710fu_nvt_firmware_parse(image, sizeof(image), &firmware), TB710FU_NVT_ERR_FW);
    fw_put32(image, 0x14u, 0x800u);

    /* Zero counts, a truncated file and a misaligned size are refused. */
    fw_put32(image, 0x14u, 0u);
    CHECK_EQ(tb710fu_nvt_firmware_parse(image, sizeof(image), &firmware), TB710FU_NVT_ERR_FW);
    fw_put32(image, 0x14u, 0x800u);
    CHECK_EQ(tb710fu_nvt_firmware_parse(image, 0x20u, &firmware), TB710FU_NVT_ERR_FW);
    CHECK_EQ(tb710fu_nvt_firmware_parse(image, sizeof(image) + 1u, &firmware), TB710FU_NVT_ERR_FW);
    CHECK_EQ(tb710fu_nvt_firmware_parse(NULL, sizeof(image), &firmware), TB710FU_NVT_ERR_PARAM);
}

/* =========================== firmware download ============================= */

struct dl_model {
    uint32_t page;
    int saw_swrst;
    int saw_auto_copy;
    int saw_boot_rdy;
    unsigned reset_reads, rek_after;
    uint8_t reset, alt_reset;
    int alt_info, bad_info;
    int bus_error;
    uint32_t g_ilm;
    uint32_t g_dlm;
    size_t ilm_written;
    size_t dlm_written;
    size_t hdr1_written;
    size_t hdr2_written;
};

static int dl_model_xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    struct dl_model *m = (struct dl_model *)ctx;
    if (!tx || len == 0u) return -1;
    if (tx[0] == 0xFFu && len == 3u) {
        m->page = ((uint32_t)tx[1] << 15) | ((uint32_t)tx[2] << 7);
        return 0;
    }
    if ((tx[0] & 0x80u) != 0u) {
        const uint32_t addr = m->page | (tx[0] & 0x7Fu);
        const size_t n = len - 1u;
        if (addr == TB710FU_NVT_SWRST_SIF && n >= 1u && tx[1] == 0x69u) m->saw_swrst = 1;
        else if (addr == TB710FU_NVT_TX_AUTO_COPY_EN && n >= 1u && tx[1] == 0x56u) m->saw_auto_copy = 1;
        else if (addr == TB710FU_NVT_BOOT_RDY && n >= 1u && tx[1] == 0x01u) m->saw_boot_rdy = 1;
        else if (addr == TB710FU_NVT_G_ILM_CHECKSUM && n == 4u)
            m->g_ilm = (uint32_t)tx[1] | ((uint32_t)tx[2] << 8) | ((uint32_t)tx[3] << 16) | ((uint32_t)tx[4] << 24);
        else if (addr == TB710FU_NVT_G_DLM_CHECKSUM && n == 4u)
            m->g_dlm = (uint32_t)tx[1] | ((uint32_t)tx[2] << 8) | ((uint32_t)tx[3] << 16) | ((uint32_t)tx[4] << 24);
        else if (addr < 0x10000u) m->ilm_written += n;
        else if (addr >= 0x100000u && addr < 0x114000u) m->dlm_written += n;
        else if (addr >= 0x114208u && addr < 0x114308u) m->hdr1_written += n;
        else if (addr >= 0x114308u && addr < 0x114408u) m->hdr2_written += n;
        return 0;
    }
    if (rx && len >= 3u) {
        const uint32_t addr = m->page | (tx[0] & 0x7Fu);
        memset(rx, 0, len);
        if (addr == TB710FU_NVT_TX_AUTO_COPY_EN) {
            rx[2] = 0x00u;
        } else if (addr == TB710FU_NVT_BLD_ILM_DLM_CRC) {
            rx[2] = 0x07u;
        } else if (addr == TB710FU_NVT_EVENT_BUF + TB710FU_NVT_EVENT_RESET_COMP && m->saw_boot_rdy) {
            if (m->bus_error) return -1;
            rx[2] = (++m->reset_reads > m->rek_after) ? m->reset : 0xa0u;
        } else if (addr == TB710FU_NVT_EVENT_BUF_E + TB710FU_NVT_EVENT_RESET_COMP && m->saw_boot_rdy) {
            rx[2] = m->alt_reset;
        } else if (((addr == TB710FU_NVT_EVENT_BUF + TB710FU_NVT_EVENT_FWINFO && !m->bad_info) ||
                    (addr == TB710FU_NVT_EVENT_BUF_E + TB710FU_NVT_EVENT_FWINFO && m->alt_info)) &&
                   m->saw_boot_rdy && len >= 40u) {
            rx[2 + 0] = 0x24u;
            rx[2 + 1] = (uint8_t)(0xFFu - 0x24u);
            rx[2 + 2] = 40u;
            rx[2 + 3] = 60u;
            rx[2 + 4] = (uint8_t)(3200u >> 8);
            rx[2 + 5] = (uint8_t)(3200u & 0xFFu);
            rx[2 + 6] = (uint8_t)(2000u >> 8);
            rx[2 + 7] = (uint8_t)(2000u & 0xFFu);
            rx[2 + 12] = 0xF1u;
            rx[2 + 34] = 0x91u;
            rx[2 + 35] = 0x5Fu;
        }
    }
    return 0;
}

static void test_nvt_download(void)
{
    static uint8_t img[0x4000];
    static uint8_t scratch[4096];
    static uint8_t rx[4096];
    struct dl_model m;
    struct tb710fu_nvt_bus bus;
    struct tb710fu_nvt_chip chip;
    struct tb710fu_nvt_dl_diag diag;
    struct tb710fu_nvt_fw_info info;
    uint8_t state = 0;

    memset(&m, 0, sizeof(m));
    m.reset = 0xa1u;
    m.rek_after = 3u;
    memset(img, 0, sizeof(img));
    fw_put32(img, 0x00u, 0x200u);      /* ILM bin */
    fw_put32(img, 0x04u, 0x000000u);   /* ILM sram */
    fw_put32(img, 0x08u, 0x0FFFu);     /* ILM size (writes 0x1000) */
    fw_put32(img, 0x0Cu, 0x1400u);     /* DLM bin */
    fw_put32(img, 0x10u, 0x100000u);   /* DLM sram */
    fw_put32(img, 0x14u, 0x07FFu);     /* DLM size (writes 0x800) */
    fw_put32(img, 0x18u, 0xF97BA55Au); /* ILM CRC */
    fw_put32(img, 0x1Cu, 0x8E59A050u); /* DLM CRC */
    img[0x20] = 0x03u;                 /* cascade_2nd_header = 1 */
    /* Header-1 at 0xF0 and Header-2 at 0x1F0 (exact TB710FU layout) */
    fw_put32(img, 0xF0u, 0x114208u);
    fw_put32(img, 0xF4u, 0xFFu);
    fw_put32(img, 0xF8u, 0x00u);
    fw_put32(img, 0x1F0u, 0x114308u);
    fw_put32(img, 0x1F4u, 0xFFu);
    fw_put32(img, 0x1F8u, 0x100u);

    bus.xfer = dl_model_xfer;
    bus.delay_ms = NULL;
    bus.ctx = &m;
    CHECK_EQ(tb710fu_nvt_chip_init(&chip, &bus, scratch, sizeof(scratch), rx, sizeof(rx)), TB710FU_NVT_OK);
    chip.event_buf = TB710FU_NVT_EVENT_BUF_E; /* Start at 0x11C400; model answers on 0x125800 */

    CHECK_EQ(tb710fu_nvt_validate_download(img, sizeof(img)), TB710FU_NVT_OK);
    fw_put32(img, 0x34u, sizeof(img) + 1u);
    CHECK_EQ(tb710fu_nvt_validate_download(img, sizeof(img)), TB710FU_NVT_ERR_FW);
    CHECK_EQ(tb710fu_nvt_download_firmware(&chip, img, sizeof(img), &diag), TB710FU_NVT_ERR_FW);
    CHECK_EQ(m.saw_swrst, 0);
    fw_put32(img, 0x34u, 0u);
    CHECK_EQ(tb710fu_nvt_download_firmware(&chip, img, sizeof(img), &diag), TB710FU_NVT_OK);
    CHECK_EQ(m.saw_swrst, 1);
    CHECK_EQ(m.saw_auto_copy, 1);
    CHECK_EQ(m.saw_boot_rdy, 1);
    CHECK_EQ(m.g_ilm, 0xF97BA55Au);
    CHECK_EQ(m.g_dlm, 0x8E59A050u);
    CHECK_EQ(m.ilm_written, 0x1000u);
    CHECK_EQ(m.dlm_written, 0x0800u);
    CHECK_EQ(m.hdr1_written, 0x0100u);
    CHECK_EQ(m.hdr2_written, 0x0100u);
    CHECK_EQ(chip.event_buf, TB710FU_NVT_EVENT_BUF);
    CHECK_EQ(diag.event_buf, TB710FU_NVT_EVENT_BUF);
    CHECK_EQ(diag.crc_flags, 0x07u);
    CHECK_EQ(diag.reset_state[0], 0xa0u);
    CHECK_EQ(tb710fu_nvt_wait_rek(&chip, &state, &info, 51u), TB710FU_NVT_OK);
    CHECK_EQ(state, 0xa1u);
    CHECK_EQ(m.reset_reads, 4u);
    m.reset = 0xa3u;
    CHECK_EQ(tb710fu_nvt_wait_rek(&chip, &state, &info, 1u), TB710FU_NVT_OK);
    m.reset = 0xffu;
    m.reset_reads = 0u;
    CHECK_EQ(tb710fu_nvt_wait_rek(&chip, &state, &info, 51u), TB710FU_NVT_ERR_TIMEOUT);
    CHECK_EQ(m.reset_reads, 51u);
    m.reset = 0xa0u;
    CHECK_EQ(tb710fu_nvt_wait_rek(&chip, &state, &info, 51u), TB710FU_NVT_ERR_TIMEOUT);
    m.bus_error = 1;
    CHECK_EQ(tb710fu_nvt_wait_rek(&chip, &state, &info, 1u), TB710FU_NVT_ERR_BUS);
    m.bus_error = 0;
    m.alt_reset = 0xa2u;
    /* Valid metadata on primary and REK on alternate cannot be combined. */
    CHECK_EQ(tb710fu_nvt_wait_rek(&chip, &state, &info, 1u), TB710FU_NVT_ERR_FW);
    CHECK_EQ(chip.event_buf, TB710FU_NVT_EVENT_BUF);
    CHECK_EQ(info.valid, 0);
    m.reset = 0xa1u;
    m.rek_after = m.reset_reads + 2u;
    CHECK_EQ(tb710fu_nvt_wait_rek(&chip, &state, &info, 3u), TB710FU_NVT_OK);
    CHECK_EQ(chip.event_buf, TB710FU_NVT_EVENT_BUF);
    CHECK_EQ(state, 0xa1u);
    m.reset = 0xa0u;
    m.alt_info = 1;
    CHECK_EQ(tb710fu_nvt_wait_rek(&chip, &state, &info, 1u), TB710FU_NVT_OK);
    CHECK_EQ(chip.event_buf, TB710FU_NVT_EVENT_BUF_E);
    CHECK_EQ(state, 0xa2u);
    CHECK_EQ(info.valid, 1);
    chip.event_buf = TB710FU_NVT_EVENT_BUF;
    m.bad_info = 1;
    m.reset = 0xa1u;
    CHECK_EQ(tb710fu_nvt_wait_rek(&chip, &state, &info, 1u), TB710FU_NVT_OK);
    CHECK_EQ(chip.event_buf, TB710FU_NVT_EVENT_BUF_E);

    CHECK_EQ(tb710fu_nvt_read_fw_info(&chip, chip.event_buf, &info), TB710FU_NVT_OK);
    CHECK_EQ(info.valid, 1);
    CHECK_EQ(info.fw_ver, 0x24u);
    CHECK_EQ(info.abs_x_max, 3200u);
    CHECK_EQ(info.abs_y_max, 2000u);
    CHECK_EQ(info.pid, 0x5F91u);
}

struct backlight_model {
    unsigned level[2];
    unsigned writes;
    bool fail_second_read;
    bool fail_second_write;
    bool mismatch_second_write;
    bool fail_restore;
};

static bool backlight_read(void *ctx, unsigned endpoint, unsigned *level)
{
    struct backlight_model *model = ctx;
    if (model->fail_second_read && endpoint == 1) return false;
    *level = model->level[endpoint];
    return true;
}

static bool backlight_write(void *ctx, unsigned endpoint, unsigned level)
{
    struct backlight_model *model = ctx;
    ++model->writes;
    if (model->fail_restore && endpoint == 0 && level == 1023u) return false;
    if (endpoint == 1 && level == 2040u &&
        (model->fail_second_write || model->mismatch_second_write)) {
        model->level[1] = (model->level[1] & 0xf00u) | (level & 0xffu);
        return !model->fail_second_write;
    }
    model->level[endpoint] = level;
    return true;
}

static void test_backlight_panel(void)
{
    struct backlight_model model = {.level = {1023u, 1023u}};
    const struct tb710fu_backlight_pair_io io = {&model, backlight_read, backlight_write};
    CHECK_EQ(tb710fu_backlight_level_for_percent(1), 41u);
    CHECK_EQ(tb710fu_backlight_level_for_percent(50), 2040u);
    CHECK_EQ(tb710fu_backlight_level_for_percent(100), 4080u);
    CHECK_EQ(tb710fu_backlight_percent_for_level(1023u), 25u);
    for (unsigned percent = 1; percent <= 100; ++percent) {
        CHECK_EQ(tb710fu_backlight_percent_for_level(tb710fu_backlight_level_for_percent(percent)),
                 percent);
    }

    /* Packed binary64 nits as seen in the macOS 27.3 swap record. */
    CHECK_EQ(tb710fu_backlight_level_for_swap_nits(UINT64_C(0x406f400000000000)), 2040u); /* 250 */
    CHECK_EQ(tb710fu_backlight_level_for_swap_nits(UINT64_C(0x407f400000000000)), 4080u); /* 500 */
    CHECK_EQ(tb710fu_backlight_level_for_swap_nits(UINT64_C(0x4089000000000000)), 4080u); /* 800 */
    CHECK_EQ(tb710fu_backlight_level_for_swap_nits(UINT64_C(0x3e70000000000000)), 1u);
    CHECK_EQ(tb710fu_backlight_level_for_swap_nits(UINT64_C(0xbff0000000000000)), 0u);
    CHECK_EQ(tb710fu_backlight_level_for_swap_nits(UINT64_C(0x7ff0000000000000)), 0u);
    CHECK_EQ(tb710fu_backlight_level_for_swap_nits(UINT64_C(0x7ff8000000000000)), 0u);
    CHECK_EQ(tb710fu_backlight_level_for_swap_nits(0u), 0u);

    model.fail_second_read = true;
    CHECK_EQ(tb710fu_backlight_apply_pair(&io, 2040u), TB710FU_BACKLIGHT_FAILED);
    CHECK_EQ(model.writes, 0u);

    model.fail_second_read = false;
    model.fail_second_write = true;
    CHECK_EQ(tb710fu_backlight_apply_pair(&io, 2040u), TB710FU_BACKLIGHT_FAILED);
    CHECK_EQ(model.writes, 4u);
    CHECK_EQ(model.level[0], 1023u);
    CHECK_EQ(model.level[1], 1023u);

    model.fail_second_write = false;
    model.mismatch_second_write = true;
    model.fail_restore = true;
    CHECK_EQ(tb710fu_backlight_apply_pair(&io, 2040u), TB710FU_BACKLIGHT_ROLLBACK_FAILED);
    CHECK_EQ(model.level[1], 1023u);

    model.mismatch_second_write = false;
    CHECK_EQ(tb710fu_backlight_apply_pair(&io, 2040u), TB710FU_BACKLIGHT_APPLIED);
    CHECK_EQ(model.level[0], 2040u);
    CHECK_EQ(model.level[1], 2040u);
}

/* ============================ Pogo keyboard ============================== */

static void test_pogo_keyboard_descriptor(void)
{
    static const uint8_t boot_layout[] = {
        0x05u, 0x01u, 0x09u, 0x06u, 0xA1u, 0x01u,   /* Desktop / Keyboard */
        0x05u, 0x07u, 0x19u, 0xE0u, 0x29u, 0xE7u,   /* modifiers 0xE0..0xE7 */
    };
    static const uint8_t led_output[] = {
        0x05u, 0x08u,                                /* Usage Page (LEDs) */
        0x19u, 0x01u, 0x29u, 0x05u,                  /* Num Lock..Kana */
        0x15u, 0x00u, 0x25u, 0x01u,                  /* Logical 0..1 */
        0x95u, 0x05u, 0x75u, 0x01u, 0x91u, 0x02u,   /* 5 data bits */
        0x95u, 0x01u, 0x75u, 0x03u, 0x91u, 0x03u,   /* 3 constant pad bits */
    };
    uint8_t led = 0u;

    /* The input half is the 8-byte boot keyboard report plus one Consumer
     * media byte (5 data bits + 3 constant bits); LED Output stays 1 byte. */
    CHECK_EQ(tb710fu_hid_report_bits(tb710fu_hid_keyboard_descriptor,
                                     tb710fu_hid_keyboard_descriptor_bytes, 0u),
             TB710FU_HID_KEYBOARD_BYTES * 8u);
    /* The LED output half is what lets macOS deliver Caps Lock feedback. */
    CHECK_EQ(tb710fu_hid_report_output_bits(tb710fu_hid_keyboard_descriptor,
                                            tb710fu_hid_keyboard_descriptor_bytes, 0u),
             TB710FU_HID_KEYBOARD_LED_BYTES * 8u);
    CHECK(contains_bytes(tb710fu_hid_keyboard_descriptor,
                         tb710fu_hid_keyboard_descriptor_bytes,
                         boot_layout, sizeof(boot_layout)));
    CHECK(contains_bytes(tb710fu_hid_keyboard_descriptor,
                         tb710fu_hid_keyboard_descriptor_bytes,
                         led_output, sizeof(led_output)));

    CHECK_EQ(tb710fu_hid_keyboard_led_report(TB710FU_HID_KEYBOARD_LED_CAPS, &led, 1u), 1u);
    CHECK_EQ(led, 0x02u);
    CHECK_EQ(tb710fu_hid_keyboard_led_report(0xFFu, &led, 1u), 1u);
    CHECK_EQ(led, 0x1Fu);
    CHECK_EQ(tb710fu_hid_keyboard_led_report(0u, &led, 0u), 0u);
}

static void test_pogo_key_mm(const uint16_t u0, const uint16_t u1,
                             struct tb710fu_pogo_key_state *st)
{
    uint8_t pay[6] = {0x12u, 0u,
                      (uint8_t)(u0 & 0xFFu), (uint8_t)(u0 >> 8),
                      (uint8_t)(u1 & 0xFFu), (uint8_t)(u1 >> 8)};
    (void)tb710fu_pogo_key_on_mmkey(st, pay, sizeof(pay));
}

static unsigned test_pogo_key_mm_flags(const uint16_t u0, const uint16_t u1,
                                       struct tb710fu_pogo_key_state *st)
{
    uint8_t pay[6] = {0x12u, 0u,
                      (uint8_t)(u0 & 0xFFu), (uint8_t)(u0 >> 8),
                      (uint8_t)(u1 & 0xFFu), (uint8_t)(u1 >> 8)};
    return tb710fu_pogo_key_on_mmkey(st, pay, sizeof(pay));
}

static void test_pogo_key_state_machine(void)
{
    struct tb710fu_pogo_key_state st;
    uint8_t rep[TB710FU_HID_KEYBOARD_BYTES];
    const uint8_t kp_a[9] = {0x11u, 0u, 0x02u, 0x04u, 0u, 0u, 0u, 0u, 0u}; /* Shift + A */
    unsigned flags;

    tb710fu_pogo_key_init(&st);
    CHECK_EQ(tb710fu_pogo_key_build_report(NULL, rep, sizeof(rep)), 0u);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, NULL, sizeof(rep)), 0u);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep) - 1u), 0u);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), TB710FU_HID_KEYBOARD_BYTES);
    CHECK(memcmp(rep, (uint8_t[9]){0}, sizeof(rep)) == 0);

    /* Plain typing keeps the 8-byte boot layout and leaves consumer byte 0. */
    tb710fu_pogo_key_on_keypress(&st, kp_a, sizeof(kp_a));
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[0], 0x02u);
    CHECK_EQ(rep[2], 0x04u);
    CHECK_EQ(rep[8], 0u);

    /* Coexistence: Shift+A held while Volume Up arrives keeps both. */
    test_pogo_key_mm(0x00E9u, 0u, &st);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[8], TB710FU_HID_KB_CSMR_VOL_UP);
    CHECK_EQ(rep[0], 0x02u);
    CHECK_EQ(rep[2], 0x04u);
    test_pogo_key_mm(0u, 0u, &st);
    {
        const uint8_t kp_up[9] = {0x11u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        tb710fu_pogo_key_on_keypress(&st, kp_up, sizeof(kp_up));
    }

    /* Standard media keys emit Consumer bits only. */
    test_pogo_key_mm(0x00E9u, 0u, &st);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[8], TB710FU_HID_KB_CSMR_VOL_UP);
    CHECK_EQ(rep[0], 0u);
    CHECK_EQ(rep[2], 0u);
    test_pogo_key_mm(0x00E9u, 0x006Fu, &st);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[8], TB710FU_HID_KB_CSMR_VOL_UP | TB710FU_HID_KB_CSMR_BRIGHT_UP);
    test_pogo_key_mm(0u, 0x006Fu, &st);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[8], TB710FU_HID_KB_CSMR_BRIGHT_UP);
    test_pogo_key_mm(0x00E2u, 0u, &st);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[8], TB710FU_HID_KB_CSMR_MUTE);
    test_pogo_key_mm(0x00EAu, 0u, &st);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[8], TB710FU_HID_KB_CSMR_VOL_DOWN);
    test_pogo_key_mm(0x0070u, 0u, &st);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[8], TB710FU_HID_KB_CSMR_BRIGHT_DOWN);

    /* Special chords: search, lock screen, and standard macOS full screen. */
    test_pogo_key_mm(0x0393u, 0u, &st);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[8], 0u);
    CHECK_EQ(rep[0], 0x08u);
    CHECK_EQ(rep[2], 0x2Cu);
    test_pogo_key_mm(0x038Eu, 0u, &st);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[8], 0u);
    CHECK_EQ(rep[0], 0x09u);
    CHECK_EQ(rep[2], 0x14u);
    test_pogo_key_mm(0x0394u, 0u, &st);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[8], 0u);
    CHECK_EQ(rep[0], 0x09u);
    CHECK_EQ(rep[2], 0x09u);
    /* Unmapped Lenovo vendor codes do not emit bogus keyboard/consumer codes. */
    test_pogo_key_mm(0x0391u, 0u, &st);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[8], 0u);
    CHECK_EQ(rep[0], 0u);
    CHECK_EQ(rep[2], 0u);
    test_pogo_key_mm(0u, 0u, &st);

    /* Star toggle: fires once per fresh press, never to OS, never on repeat. */
    flags = test_pogo_key_mm_flags(0x0398u, 0u, &st);
    CHECK_EQ(flags, TB710FU_POGO_KEY_FLAG_FN_TOGGLED);
    CHECK_EQ(st.fn_mode, 1);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[8], 0u);
    flags = test_pogo_key_mm_flags(0x0398u, 0u, &st);
    CHECK_EQ(flags, 0u);
    CHECK_EQ(st.fn_mode, 1);
    /* Fn mode: all nine F positions and 0x46 -> F7 (0x40). */
    test_pogo_key_mm(0x00E2u, 0u, &st);
    tb710fu_pogo_key_build_report(&st, rep, sizeof(rep));
    CHECK_EQ(rep[2], 0x3Au); /* F1 */
    test_pogo_key_mm(0x00EAu, 0u, &st);
    tb710fu_pogo_key_build_report(&st, rep, sizeof(rep));
    CHECK_EQ(rep[2], 0x3Bu); /* F2 */
    test_pogo_key_mm(0x00E9u, 0u, &st);
    tb710fu_pogo_key_build_report(&st, rep, sizeof(rep));
    CHECK_EQ(rep[2], 0x3Cu); /* F3 */
    test_pogo_key_mm(0x0391u, 0u, &st);
    tb710fu_pogo_key_build_report(&st, rep, sizeof(rep));
    CHECK_EQ(rep[2], 0x3Du); /* F4 */
    test_pogo_key_mm(0x0070u, 0u, &st);
    tb710fu_pogo_key_build_report(&st, rep, sizeof(rep));
    CHECK_EQ(rep[2], 0x3Eu); /* F5 */
    test_pogo_key_mm(0x006Fu, 0u, &st);
    tb710fu_pogo_key_build_report(&st, rep, sizeof(rep));
    CHECK_EQ(rep[2], 0x3Fu); /* F6 */
    test_pogo_key_mm(0x0394u, 0u, &st);
    tb710fu_pogo_key_build_report(&st, rep, sizeof(rep));
    CHECK_EQ(rep[2], 0x41u); /* F8 */
    test_pogo_key_mm(0x0395u, 0u, &st);
    tb710fu_pogo_key_build_report(&st, rep, sizeof(rep));
    CHECK_EQ(rep[2], 0x42u); /* F9 */
    test_pogo_key_mm(0u, 0u, &st);
    {
        const uint8_t kp_f7[9] = {0x11u, 0u, 0u, 0x46u, 0u, 0u, 0u, 0u, 0u};
        tb710fu_pogo_key_on_keypress(&st, kp_f7, sizeof(kp_f7));
        tb710fu_pogo_key_build_report(&st, rep, sizeof(rep));
        CHECK_EQ(rep[2], 0x40u); /* F7 */
    }

    /* Busy guard: 0x46 held blocks star toggle. */
    flags = test_pogo_key_mm_flags(0x0398u, 0u, &st);
    CHECK_EQ(flags, 0u);
    CHECK_EQ(st.fn_mode, 1); /* still FnMode */
    test_pogo_key_mm(0u, 0u, &st);
    {
        const uint8_t kp_up[9] = {0x11u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        tb710fu_pogo_key_on_keypress(&st, kp_up, sizeof(kp_up)); /* release 0x46 */
    }
    /* Busy guard: held F-row media key blocks star toggle. */
    test_pogo_key_mm(0x00E9u, 0u, &st);
    flags = test_pogo_key_mm_flags(0x00E9u, 0x0398u, &st);
    CHECK_EQ(flags, 0u);
    CHECK_EQ(st.fn_mode, 1);
    /* Releasing F-row while star remains held must NOT toggle late. */
    flags = test_pogo_key_mm_flags(0x0398u, 0u, &st);
    CHECK_EQ(flags, 0u);
    CHECK_EQ(st.fn_mode, 1);
    /* Releasing star and pressing again with idle row toggles back to media. */
    test_pogo_key_mm(0u, 0u, &st);
    flags = test_pogo_key_mm_flags(0x0398u, 0u, &st);
    CHECK_EQ(flags, TB710FU_POGO_KEY_FLAG_FN_TOGGLED);
    CHECK_EQ(st.fn_mode, 0);
    test_pogo_key_mm(0u, 0u, &st);
    /* Star arriving simultaneously with an F-row key is also busy. */
    flags = test_pogo_key_mm_flags(0x0398u, 0x00E2u, &st);
    CHECK_EQ(flags, 0u);
    CHECK_EQ(st.fn_mode, 0);
    test_pogo_key_mm(0u, 0u, &st);

    /* Touchpad toggle edge flag and dedup. */
    flags = test_pogo_key_mm_flags(0x0392u, 0u, &st);
    CHECK_EQ(flags, TB710FU_POGO_KEY_FLAG_TP_TOGGLED);
    CHECK_EQ(test_pogo_key_mm_flags(0x0392u, 0u, &st), 0u);
    test_pogo_key_mm(0u, 0u, &st);

    /* Release all preserves Fn lock; dedup respects 6KRO. */
    st.fn_mode = 1;
    tb710fu_pogo_key_on_keypress(&st, kp_a, sizeof(kp_a));
    test_pogo_key_mm(0x00E9u, 0u, &st); /* F3 = 0x3C */
    tb710fu_pogo_key_release_all(&st);
    CHECK_EQ(st.fn_mode, 1);
    CHECK_EQ(tb710fu_pogo_key_build_report(&st, rep, sizeof(rep)), 9u);
    CHECK_EQ(rep[0], 0u);
    CHECK_EQ(rep[2], 0u);
    CHECK_EQ(rep[8], 0u);
    st.fn_mode = 0;
}

static void mt2_decode_finger(const uint8_t *finger, int *x, int *y,
                              unsigned *type, unsigned *state,
                              unsigned *identifier, unsigned *angle)
{
    int decoded_x = (int)((unsigned)finger[0] | ((unsigned)(finger[1] & 0x1Fu) << 8));
    int decoded_y = (int)(((unsigned)finger[1] >> 5) | ((unsigned)finger[2] << 3) |
                          ((unsigned)(finger[3] & 0x03u) << 11));
    if (decoded_x & 0x1000) decoded_x -= 0x2000;
    if (decoded_y & 0x1000) decoded_y -= 0x2000;
    *x = decoded_x;
    *y = decoded_y;
    *type = (finger[3] >> 2) & 0x07u;
    *state = (finger[3] >> 5) & 0x07u;
    *identifier = finger[8] & 0x0Fu;
    *angle = (finger[8] >> 5) & 0x07u;
}

static void mt2_contact(struct tb710fu_pogo_tp_contact *contact, unsigned id,
                        unsigned tip, unsigned x, unsigned y)
{
    contact->id = (uint8_t)id;
    contact->tip = (uint8_t)tip;
    contact->x = (uint16_t)x;
    contact->y = (uint16_t)y;
}

static void test_pogo_trackpad_descriptor(void)
{
    static const uint8_t touchpad_collection[] = {
        0x05u, 0x0Du, 0x09u, 0x05u, 0xA1u, 0x01u
    };

    CHECK_EQ(tb710fu_pogo_tp_descriptor_bytes, 154u);
    CHECK_EQ(tb710fu_hid_report_bits(tb710fu_pogo_tp_descriptor,
                                     tb710fu_pogo_tp_descriptor_bytes, 0x02u),
             TB710FU_MT2_FIRST_PAYLOAD_BITS);
    CHECK_EQ(tb710fu_hid_report_bits(tb710fu_pogo_tp_descriptor,
                                     tb710fu_pogo_tp_descriptor_bytes, 0x31u),
             TB710FU_MT2_REPORT_MAX * 8u);
    CHECK_EQ(tb710fu_hid_report_bits(tb710fu_pogo_tp_descriptor,
                                     tb710fu_pogo_tp_descriptor_bytes, 0x3Fu),
             16u * 8u);
    CHECK_EQ(tb710fu_hid_report_bits(tb710fu_pogo_tp_descriptor,
                                     tb710fu_pogo_tp_descriptor_bytes, 0x44u),
             0x056Bu * 8u);
    CHECK(contains_bytes(tb710fu_pogo_tp_descriptor,
                         tb710fu_pogo_tp_descriptor_bytes,
                         touchpad_collection, sizeof(touchpad_collection)));
}

static uint32_t mt_header_ts21(const uint8_t *report)
{
    return (uint32_t)((unsigned)report[1] | ((unsigned)report[2] << 8) |
                      ((unsigned)report[3] << 16)) >> 3;
}

static void test_pogo_trackpad_reports(void)
{
    struct tb710fu_pogo_tp_state state;
    struct tb710fu_pogo_tp_contact contacts[4];
    struct tb710fu_pogo_tp_report reports[TB710FU_POGO_TP_MAX_REPORTS];
    int x, y;
    unsigned type, finger_state, identifier, angle;
    unsigned n;
    uint64_t t = 1000000000ull;

    tb710fu_pogo_tp_init(&state);
    mt2_contact(&contacts[0], 3u, 1u, 0u, 0u);
    n = tb710fu_pogo_tp_feed(&state, t, contacts, 1u, 0u, reports);
    CHECK_EQ(n, 1u);
    CHECK_EQ(reports[0].length, 13u); /* 4-byte MTCompactV7 header + 9 */
    CHECK_EQ(reports[0].bytes[0], 0x31u);
    CHECK_EQ(mt_header_ts21(reports[0].bytes), 0u);
    CHECK_EQ(reports[0].bytes[4], 0x81u);
    CHECK_EQ(reports[0].bytes[5], 0xD7u);
    CHECK_EQ(reports[0].bytes[6], 0xF9u);
    CHECK_EQ(reports[0].bytes[7], 0x6Bu);  /* type 2, state Start(3) */
    CHECK_EQ(reports[0].bytes[8], 100u);
    CHECK_EQ(reports[0].bytes[9], 100u);
    CHECK_EQ(reports[0].bytes[10], 30u);
    CHECK_EQ(reports[0].bytes[11], 10u);   /* light touch pressure */
    CHECK_EQ(reports[0].bytes[12], 0x81u); /* slot 1, neutral angle bits 4 */
    mt2_decode_finger(&reports[0].bytes[4], &x, &y, &type, &finger_state,
                      &identifier, &angle);
    CHECK_EQ(x, -2175);
    CHECK_EQ(y, -50);
    CHECK_EQ(2 * x, -4350);
    CHECK_EQ(2 * y + 5000, 4900);
    CHECK_EQ(type, TB710FU_MT2_FINGER_INDEX);
    CHECK_EQ(finger_state, TB710FU_MT2_STATE_START);
    CHECK_EQ(identifier, 1u);
    CHECK_EQ(angle, 4u);
    CHECK_EQ(state.active, (uint16_t)(1u << 3));

    /* Burst frames within the same millisecond still advance ts21 by +1 ms. */
    n = tb710fu_pogo_tp_feed(&state, t + 200000ull, contacts, 1u, 0u, reports);
    CHECK_EQ(n, 1u);
    CHECK_EQ(mt_header_ts21(reports[0].bytes), 1u);

    /* Moving the same contact stays Active and reaches the opposite corner. */
    mt2_contact(&contacts[0], 3u, 1u, TB710FU_POGO_TP_X_MAX, TB710FU_POGO_TP_Y_MAX);
    n = tb710fu_pogo_tp_feed(&state, t + 100000000ull, contacts, 1u, 0u, reports);
    CHECK_EQ(n, 1u);
    CHECK_EQ(reports[0].length, 13u);
    CHECK_EQ(mt_header_ts21(reports[0].bytes), 100u);
    CHECK_EQ(reports[0].bytes[7], 0x8Au);  /* type 2, Active(4) */
    mt2_decode_finger(&reports[0].bytes[4], &x, &y, &type, &finger_state,
                      &identifier, &angle);
    CHECK_EQ(x, 2175);
    CHECK_EQ(y, -2500);
    CHECK_EQ(identifier, 1u);
    CHECK_EQ(angle, 4u);
    CHECK_EQ(finger_state, TB710FU_MT2_STATE_ACTIVE);

    /* A second contact gets slot 2 while the first keeps slot 1. */
    mt2_contact(&contacts[1], 5u, 1u, 1605u, 939u);
    n = tb710fu_pogo_tp_feed(&state, t + 200000000ull, contacts, 2u, 0u, reports);
    CHECK_EQ(n, 1u);
    CHECK_EQ(reports[0].length, 22u);
    mt2_decode_finger(&reports[0].bytes[4], &x, &y, &type, &finger_state,
                      &identifier, &angle);
    CHECK_EQ(identifier, 1u);
    CHECK_EQ(finger_state, TB710FU_MT2_STATE_ACTIVE);
    mt2_decode_finger(&reports[0].bytes[13], &x, &y, &type, &finger_state,
                      &identifier, &angle);
    CHECK_EQ(identifier, 2u);
    CHECK_EQ(angle, 4u);
    CHECK_EQ(finger_state, TB710FU_MT2_STATE_START);
    CHECK_EQ(x, -1);
    CHECK_EQ(y, -1274);
    CHECK_EQ(2 * y + 5000, 2452);

    /* Dropping slot 1 leaves slot 2 Active and appends Stop for slot 1. */
    n = tb710fu_pogo_tp_feed(&state, t + 300000000ull, &contacts[1], 1u, 0u, reports);
    CHECK_EQ(n, 1u);
    CHECK_EQ(reports[0].length, 22u);
    mt2_decode_finger(&reports[0].bytes[4], &x, &y, &type, &finger_state,
                      &identifier, &angle);
    CHECK_EQ(identifier, 2u);
    CHECK_EQ(finger_state, TB710FU_MT2_STATE_ACTIVE);
    mt2_decode_finger(&reports[0].bytes[13], &x, &y, &type, &finger_state,
                      &identifier, &angle);
    CHECK_EQ(identifier, 1u);
    CHECK_EQ(finger_state, TB710FU_MT2_STATE_STOP);
    CHECK_EQ(x, 2175);
    CHECK_EQ(y, -2500);
    CHECK_EQ(reports[0].bytes[17], 0u);
    CHECK_EQ(reports[0].bytes[20], 0u);
    CHECK_EQ(state.active, (uint16_t)(1u << 5));

    /* Tip=0 release emits Stop (400 ms) then an empty 4-byte frame (401 ms). */
    mt2_contact(&contacts[0], 5u, 0u, 1605u, 939u);
    n = tb710fu_pogo_tp_feed(&state, t + 400000000ull, contacts, 1u, 0u, reports);
    CHECK_EQ(n, 2u);
    CHECK_EQ(reports[0].length, 13u);
    CHECK_EQ(reports[0].bytes[0], 0x31u);
    CHECK_EQ(mt_header_ts21(reports[0].bytes), 400u);
    mt2_decode_finger(&reports[0].bytes[4], &x, &y, &type, &finger_state,
                      &identifier, &angle);
    CHECK_EQ(finger_state, TB710FU_MT2_STATE_STOP);
    CHECK_EQ(identifier, 2u);
    CHECK_EQ(angle, 4u);
    CHECK_EQ(reports[0].bytes[8], 0u);
    CHECK_EQ(reports[0].bytes[11], 0u);
    CHECK_EQ(reports[1].length, TB710FU_MT2_HEADER_BYTES);
    CHECK_EQ(reports[1].bytes[0], 0x31u);
    CHECK_EQ(mt_header_ts21(reports[1].bytes), 401u);
    CHECK_EQ(state.active, 0u);
    CHECK_EQ(state.slot_id[5], 0u);

    /* A brand-new contact on the next frame avoids retired slot 2. */
    mt2_contact(&contacts[0], 9u, 1u, 1000u, 500u);
    n = tb710fu_pogo_tp_feed(&state, t + 402000000ull, contacts, 1u, 0u, reports);
    CHECK_EQ(n, 1u);
    mt2_decode_finger(&reports[0].bytes[4], &x, &y, &type, &finger_state,
                      &identifier, &angle);
    CHECK(identifier != 2u);   /* slot 2 was in retired_last and is skipped */
    CHECK(identifier >= 1u && identifier <= TB710FU_MT2_MAX_FINGERS);

    /* Repeated release entries for an already lifted id produce no report. */
    mt2_contact(&contacts[0], 9u, 0u, 1000u, 500u);
    (void)tb710fu_pogo_tp_feed(&state, t + 500000000ull, contacts, 1u, 0u, reports);
    n = tb710fu_pogo_tp_feed(&state, t + 500000000ull, contacts, 1u, 0u, reports);
    CHECK_EQ(n, 0u);

    /* Button-only edges are 4-byte header reports with button in bit 0. */
    tb710fu_pogo_tp_init(&state);
    n = tb710fu_pogo_tp_feed(&state, t, NULL, 0u, 1u, reports);
    CHECK_EQ(n, 1u);
    CHECK_EQ(reports[0].length, TB710FU_MT2_HEADER_BYTES);
    CHECK_EQ(reports[0].bytes[0], 0x31u);
    CHECK_EQ(reports[0].bytes[1], 1u);
    CHECK_EQ(tb710fu_pogo_tp_feed(&state, t + 1000000ull, NULL, 0u, 1u, reports), 0u);
    n = tb710fu_pogo_tp_feed(&state, t + 2000000ull, NULL, 0u, 0u, reports);
    CHECK_EQ(n, 1u);
    CHECK_EQ(reports[0].length, 4u);
    CHECK_EQ(mt_header_ts21(reports[0].bytes), 2u);

    /* A physical click with an active contact raises only primary pressure. */
    tb710fu_pogo_tp_init(&state);
    mt2_contact(&contacts[0], 7u, 1u, 1605u, 939u);
    mt2_contact(&contacts[1], 8u, 1u, 1700u, 950u);
    n = tb710fu_pogo_tp_feed(&state, t, contacts, 2u, 1u, reports);
    CHECK_EQ(n, 1u);
    CHECK_EQ(reports[0].length, 22u);
    CHECK_EQ(reports[0].bytes[1], 1u);
    CHECK_EQ(reports[0].bytes[11], 100u);   /* primary pressure ~200 g */
    CHECK_EQ(reports[0].bytes[20], 10u);    /* second finger stays ~20 g */
    n = tb710fu_pogo_tp_feed(&state, t + 10000000ull, NULL, 0u, 0u, reports);
    CHECK_EQ(n, 2u);
    CHECK_EQ(reports[0].bytes[1], (10u << 3) & 0xFFu);

    /* Cancel flushes active contacts exactly once. */
    tb710fu_pogo_tp_init(&state);
    mt2_contact(&contacts[0], 1u, 1u, 1605u, 939u);
    CHECK_EQ(tb710fu_pogo_tp_feed(&state, t, contacts, 1u, 0u, reports), 1u);
    n = tb710fu_pogo_tp_cancel(&state, t + 1000000ull, reports);
    CHECK(n >= 1u);
    CHECK_EQ(state.active, 0u);
    CHECK_EQ(tb710fu_pogo_tp_cancel(&state, t + 2000000ull, reports), 0u);

    /* A held physical button can outlive the last finger at detach. */
    tb710fu_pogo_tp_init(&state);
    CHECK_EQ(tb710fu_pogo_tp_feed(&state, t, NULL, 0u, 1u, reports), 1u);
    CHECK_EQ(state.active, 0u);
    CHECK_EQ(state.last_button, 1u);
    CHECK_EQ(tb710fu_pogo_tp_cancel(&state, t + 1000000ull, reports), 1u);
    CHECK_EQ(state.last_button, 0u);
    CHECK_EQ(tb710fu_pogo_tp_cancel(&state, t + 2000000ull, reports), 0u);

    /* Out-of-range raw coordinates clamp to the physical surface. */
    tb710fu_pogo_tp_init(&state);
    mt2_contact(&contacts[0], 2u, 1u, 65535u, 65535u);
    CHECK_EQ(tb710fu_pogo_tp_feed(&state, t, contacts, 1u, 0u, reports), 1u);
    mt2_decode_finger(&reports[0].bytes[4], &x, &y, &type, &finger_state,
                      &identifier, &angle);
    CHECK_EQ(x, 2175);
    CHECK_EQ(y, -2500);
    CHECK_EQ(angle, 4u);
}

static void test_pogo_trackpad_features(void)
{
    uint8_t out[160];
    uint8_t cache[160];
    uint8_t request[4];
    size_t n = 0u;
    size_t cached_len = 0u;

    CHECK_EQ(tb710fu_pogo_tp_get_report(0xD1u, NULL, 0u, out, sizeof(out), &n), 1);
    CHECK_EQ(n, 2u);
    CHECK_EQ(out[0], 0xD1u);
    CHECK_EQ(out[1], 0x6Eu);   /* Family ID 110 (Apple Silicon FIFO) */
    CHECK_EQ(tb710fu_pogo_tp_get_report(0xD3u, NULL, 0u, out, sizeof(out), &n), 1);
    CHECK_EQ(n, 15u);
    CHECK_EQ(out[0], 0xD3u);
    CHECK_EQ(out[1], 0x01u);
    CHECK_EQ(out[2], 18u);     /* rows 18 */
    CHECK_EQ(out[3], 26u);     /* columns 26 */
    CHECK_EQ(out[9], 0x00u);   /* Max Packet Size = 1024 LE at payload[8..11] */
    CHECK_EQ(out[10], 0x04u);
    CHECK_EQ(out[11], 0x00u);
    CHECK_EQ(out[12], 0x00u);
    CHECK_EQ(tb710fu_pogo_tp_get_report(0xD0u, NULL, 0u, out, sizeof(out), &n), 1);
    CHECK_EQ(n, 16u);
    CHECK_EQ(tb710fu_pogo_tp_get_report(0xA1u, NULL, 0u, out, sizeof(out), &n), 1);
    CHECK_EQ(n, 7u);
    CHECK_EQ(tb710fu_pogo_tp_get_report(0x7Fu, NULL, 0u, out, sizeof(out), &n), 1);
    CHECK_EQ(n, 3u);
    CHECK_EQ(tb710fu_pogo_tp_get_report(0xC8u, NULL, 0u, out, sizeof(out), &n), 1);
    CHECK_EQ(n, 2u);
    CHECK_EQ(out[1], 0x08u);
    CHECK_EQ(tb710fu_pogo_tp_get_report(0x02u, NULL, 0u, out, sizeof(out), &n), 1);
    CHECK_EQ(n, 2u);
    CHECK_EQ(out[0], 0x02u);
    CHECK_EQ(out[1], 0x01u);
    CHECK_EQ(tb710fu_pogo_tp_get_report(0x00u, NULL, 0u, out, sizeof(out), &n), 1);
    CHECK_EQ(n, 2u);
    CHECK_EQ(out[0], 0x00u);
    CHECK_EQ(out[1], 0x01u);

    /* D9 describes the physical 87.00 x 49.00 mm Pogo surface with 16B payload. */
    CHECK_EQ(tb710fu_pogo_tp_get_report(0xD9u, NULL, 0u, out, sizeof(out), &n), 1);
    CHECK_EQ(n, 17u);
    CHECK_EQ(out[0], 0xD9u);
    CHECK_EQ(out[1], 0xFCu);   /* width 8700 = 0x21FC */
    CHECK_EQ(out[2], 0x21u);
    CHECK_EQ(out[3], 0u);
    CHECK_EQ(out[4], 0u);
    CHECK_EQ(out[5], 0x24u);   /* height 4900 = 0x1324 */
    CHECK_EQ(out[6], 0x13u);
    CHECK_EQ(out[9], 0x02u);   /* minX -4350 = 0xEF02 */
    CHECK_EQ(out[10], 0xEFu);
    CHECK_EQ(out[11], 0u);     /* minY 0 */
    CHECK_EQ(out[12], 0u);
    CHECK_EQ(out[13], 0xFEu);  /* maxX +4350 = 0x10FE */
    CHECK_EQ(out[14], 0x10u);
    CHECK_EQ(out[15], 0x24u);  /* maxY +4900 = 0x1324 */
    CHECK_EQ(out[16], 0x13u);

    /* 0xDB aggregate report is declined so the driver reads 6 individual TLVs. */
    CHECK_EQ(tb710fu_pogo_tp_get_report(0xDBu, NULL, 0u, out, sizeof(out), &n), 0);
    CHECK_EQ(n, 0u);
    /* macOS 27 also asks for report 0x73: id plus the one advertised byte. */
    CHECK_EQ(tb710fu_pogo_tp_get_report(0x73u, NULL, 0u, out, sizeof(out), &n), 1);
    CHECK_EQ(n, 2u);
    CHECK_EQ(out[0], 0x73u);
    CHECK_EQ(out[1], 0x01u);
    CHECK_EQ(tb710fu_pogo_tp_get_report(0x99u, NULL, 0u, out, sizeof(out), &n), 0);
    CHECK_EQ(n, 0u);
    CHECK_EQ(tb710fu_pogo_tp_get_report(0x01u, NULL, 0u, out, sizeof(out), &n), 0);

    /* Feature command received with report id 0x01; its reply is served by a
     * later getReport(0x01). */
    request[0] = 0x01u;
    request[1] = 0xD3u;
    request[2] = 0u;
    request[3] = 0u;
    CHECK_EQ(tb710fu_pogo_tp_make_reply(request, sizeof(request),
                                        cache, sizeof(cache), &cached_len), 1);
    CHECK_EQ(cached_len, 5u);
    CHECK_EQ(cache[0], 0x01u);
    CHECK_EQ(cache[1], 0xD3u);
    CHECK_EQ(cache[2], 0x00u);
    CHECK_EQ(cache[3], 0x0Eu);
    CHECK_EQ(cache[4], 0x00u);
    CHECK_EQ(tb710fu_pogo_tp_get_report(0x01u, cache, cached_len,
                                       out, sizeof(out), &n), 1);
    CHECK_EQ(n, 5u);
    CHECK(memcmp(out, cache, 5u) == 0);

    request[1] = 0xDBu;
    CHECK_EQ(tb710fu_pogo_tp_make_reply(request, sizeof(request),
                                        cache, sizeof(cache), &cached_len), 0);
    CHECK_EQ(cached_len, 0u);
    request[1] = 0xD9u;
    CHECK_EQ(tb710fu_pogo_tp_make_reply(request, sizeof(request),
                                        cache, sizeof(cache), &cached_len), 1);
    CHECK_EQ(cached_len, 17u);
    CHECK_EQ(cache[0], 0xD9u);
    CHECK_EQ(cache[1], 0xFCu);
    CHECK_EQ(cache[5], 0x24u);
    request[1] = 0x7Fu;
    CHECK_EQ(tb710fu_pogo_tp_make_reply(request, sizeof(request),
                                        cache, sizeof(cache), &cached_len), 1);
    CHECK_EQ(cached_len, 5u);
    CHECK_EQ(cache[1], 0x7Fu);
    CHECK_EQ(cache[3], 0x02u);
    request[1] = 0x73u;
    CHECK_EQ(tb710fu_pogo_tp_make_reply(request, sizeof(request),
                                        cache, sizeof(cache), &cached_len), 1);
    CHECK_EQ(cached_len, 5u);
    CHECK_EQ(cache[0], 0x01u);
    CHECK_EQ(cache[1], 0x73u);
    CHECK_EQ(cache[3], 0x01u);
    CHECK_EQ(cache[4], 0x00u);
    CHECK_EQ(tb710fu_pogo_tp_get_report(0x01u, cache, cached_len,
                                       out, sizeof(out), &n), 1);
    CHECK_EQ(n, 5u);
    CHECK(memcmp(out, cache, 5u) == 0);
    request[1] = 0x55u;
    CHECK_EQ(tb710fu_pogo_tp_make_reply(request, sizeof(request),
                                        cache, sizeof(cache), &cached_len), 0);
    CHECK_EQ(cached_len, 0u);
    CHECK_EQ(tb710fu_pogo_tp_make_reply(request, 1u, cache, sizeof(cache), &cached_len), 0);
    CHECK_EQ(tb710fu_pogo_tp_make_reply(request, sizeof(request),
                                        cache, 4u, &cached_len), 0);
}

static void test_pogo_trackpad_curve_scale(void)
{
    CHECK_EQ(tb710fu_pogo_tp_scale_gain(65536u, 65536u), 65536u);
    CHECK_EQ(tb710fu_pogo_tp_scale_gain(39322u, 65536u), 39322u);
    CHECK_EQ(tb710fu_pogo_tp_scale_gain(0u, 163840u), 0u);
    /* 2.5x linear degree-root multiplier in 16.16 is 163840 */
    CHECK_EQ(tb710fu_pogo_tp_scale_gain(65536u, 163840u), 163840u);
    CHECK_EQ(tb710fu_pogo_tp_scale_gain(58982u, 163840u), 147455u);
    CHECK_EQ(tb710fu_pogo_tp_scale_gain(39322u, 163840u), 98305u);
    /* 2.4x linear multiplier rounded in 16.16 is 157286 */
    CHECK_EQ(tb710fu_pogo_tp_scale_gain(65536u, 157286u), 157286u);
    CHECK_EQ(tb710fu_pogo_tp_scale_gain(58982u, 157286u), 141556u);
    CHECK_EQ(tb710fu_pogo_tp_scale_gain(2000000000u, 131072u), 0x7fffffffu);
}

static void test_pogo_led(void)
{
    struct tb710fu_pogo_led_state led;
    struct tb710fu_pogo_led_status snap;

    tb710fu_pogo_led_init(&led);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 0);

    /* A new link must synchronise the host state once, even when it is off. */
    tb710fu_pogo_led_note_link_refresh(&led);
    CHECK_EQ(led.link_epoch, 1u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 1);
    tb710fu_pogo_led_note_send(&led, 0u, 1);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 0);
    CHECK_EQ(led.applied_caps, 0u);

    /* Outside a local toggle window host output remains authoritative. */
    tb710fu_pogo_led_note_host_caps(&led, 1u);
    CHECK_EQ(led.desired_caps, 1u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 1);
    tb710fu_pogo_led_note_send(&led, 1u, 1);
    CHECK_EQ(led.applied_caps, 1u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 0);
    tb710fu_pogo_led_note_host_caps(&led, 0u);
    CHECK_EQ(led.desired_caps, 0u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 1);
    tb710fu_pogo_led_note_send(&led, 0u, 1);
    CHECK_EQ(led.applied_caps, 0u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 0);

    /* Duplicate host outputs are harmless and do not create a send loop. */
    tb710fu_pogo_led_note_host_caps(&led, 0u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 0);

    /* A failed write leaves the value pending and cannot claim it applied. */
    tb710fu_pogo_led_note_host_caps(&led, 1u);
    tb710fu_pogo_led_note_send(&led, 1u, 0);
    CHECK_EQ(led.applied_epoch, 0u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 1);
    CHECK_EQ(led.send_failures, 1u);

    /* Detach preserves the host's desired state; reconnect re-applies it. */
    tb710fu_pogo_led_note_link_lost(&led);
    CHECK_EQ(led.desired_caps, 1u);
    CHECK_EQ(led.applied_epoch, 0u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 1);
    tb710fu_pogo_led_note_link_refresh(&led);
    CHECK_EQ(led.link_epoch, 2u);
    CHECK_EQ(led.desired_caps, 1u);
    tb710fu_pogo_led_note_send(&led, 1u, 1);
    CHECK_EQ(led.applied_caps, 1u);
    CHECK_EQ(led.applied_epoch, 2u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 0);

    /* Wake/enable retry changes the epoch even when the value is unchanged. */
    tb710fu_pogo_led_note_link_refresh(&led);
    CHECK_EQ(led.link_epoch, 3u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 1);
    tb710fu_pogo_led_note_send(&led, 1u, 1);
    CHECK_EQ(led.resends, 1u);

    /* Rapid host changes coalesce to the last state. */
    for (unsigned i = 0u; i < 100u; ++i) {
        tb710fu_pogo_led_note_host_caps(&led, (i & 1u) == 0u ? 1u : 0u);
    }
    CHECK_EQ(led.desired_caps, 0u);
    tb710fu_pogo_led_note_send(&led, 0u, 1);
    CHECK_EQ(led.applied_caps, 0u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&led), 0);

    tb710fu_pogo_led_snapshot(&led, &snap);
    CHECK_EQ(snap.desired_caps, 0u);
    CHECK_EQ(snap.applied_caps, 0u);
    CHECK_EQ(snap.link_epoch, 3u);
    CHECK_EQ(snap.system_updates, 104u);
    CHECK_EQ(snap.send_attempts, 7u);
    CHECK_EQ(snap.send_successes, 6u);
    CHECK_EQ(snap.send_failures, 1u);

    /* Physical key-edge mirror: local toggle wins over the immediate host
     * Caps=0 echo during the guard window, then host updates work again. */
    struct tb710fu_pogo_led_state mirrored;
    tb710fu_pogo_led_init(&mirrored);
    tb710fu_pogo_led_note_link_refresh(&mirrored);
    tb710fu_pogo_led_note_send(&mirrored, 0u, 1);

    tb710fu_pogo_led_note_local_toggle(&mirrored);
    CHECK_EQ(mirrored.desired_caps, 1u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&mirrored), 1);
    tb710fu_pogo_led_note_host_caps_suppressed(&mirrored);
    CHECK_EQ(mirrored.desired_caps, 1u);
    CHECK_EQ(mirrored.system_updates, 1u);
    tb710fu_pogo_led_note_send(&mirrored, 1u, 1);
    CHECK_EQ(mirrored.applied_caps, 1u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&mirrored), 0);

    /* A held key produces only one toggle; the next press toggles back. */
    tb710fu_pogo_led_note_local_toggle(&mirrored);
    CHECK_EQ(mirrored.desired_caps, 0u);
    tb710fu_pogo_led_note_host_caps_suppressed(&mirrored);
    CHECK_EQ(mirrored.desired_caps, 0u);
    tb710fu_pogo_led_note_send(&mirrored, 0u, 1);
    CHECK_EQ(mirrored.applied_caps, 0u);

    /* Window expiry: explicit host changes take effect again. */
    tb710fu_pogo_led_note_host_caps(&mirrored, 1u);
    CHECK_EQ(mirrored.desired_caps, 1u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&mirrored), 1);
    tb710fu_pogo_led_note_send(&mirrored, 1u, 1);
    CHECK_EQ(mirrored.applied_caps, 1u);

    /* Local toggle state survives detach/attach and is re-sent on relink. */
    tb710fu_pogo_led_note_link_lost(&mirrored);
    CHECK_EQ(mirrored.desired_caps, 1u);
    tb710fu_pogo_led_note_link_refresh(&mirrored);
    CHECK_EQ(mirrored.desired_caps, 1u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&mirrored), 1);
    tb710fu_pogo_led_note_send(&mirrored, 1u, 1);
    CHECK_EQ(mirrored.applied_caps, 1u);
    CHECK_EQ(mirrored.link_epoch, 2u);

    /* Racing host LED change during an in-flight send credits the sent
     * byte rather than overwriting the newer desired state. */
    struct tb710fu_pogo_led_state racing;
    tb710fu_pogo_led_init(&racing);
    tb710fu_pogo_led_note_link_refresh(&racing);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&racing), 1);
    tb710fu_pogo_led_note_host_caps(&racing, 1u);
    tb710fu_pogo_led_note_send(&racing, 0u, 1);
    CHECK_EQ(racing.desired_caps, 1u);
    CHECK_EQ(racing.applied_caps, 0u);
    CHECK_EQ(racing.last_success_caps, 0u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&racing), 1);
    tb710fu_pogo_led_note_host_caps(&racing, 0u);
    tb710fu_pogo_led_note_send(&racing, 1u, 1);
    CHECK_EQ(racing.desired_caps, 0u);
    CHECK_EQ(racing.applied_caps, 1u);
    CHECK_EQ(racing.last_success_caps, 1u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&racing), 1);
    tb710fu_pogo_led_note_send(&racing, 0u, 1);
    CHECK_EQ(racing.applied_caps, 0u);
    CHECK_EQ(tb710fu_pogo_led_wants_send(&racing), 0);
}

static void test_pogo_trackpad_pure_move_and_freeze(void)
{
    struct tb710fu_pogo_tp_state state;
    struct tb710fu_pogo_tp_contact contacts[2];
    struct tb710fu_pogo_tp_report reports[TB710FU_POGO_TP_MAX_REPORTS];
    const uint64_t t0 = 1000000000ull;
    int x, y, last_x, last_y;
    unsigned type, st, ident, angle, n;

    /* Idle state: non-empty tip frame is NOT pure move; empty frame IS. */
    tb710fu_pogo_tp_init(&state);
    mt2_contact(&contacts[0], 3u, 1u, 1000u, 900u);
    CHECK_EQ(tb710fu_pogo_tp_is_pure_move(&state, contacts, 1u, 0u), 0);
    CHECK_EQ(tb710fu_pogo_tp_is_pure_move(&state, NULL, 0u, 0u), 1);

    /* Touch-down emits START; subsequent motion without tip/button change is pure. */
    CHECK_EQ(tb710fu_pogo_tp_feed(&state, t0, contacts, 1u, 0u, reports), 1u);
    mt2_decode_finger(&reports[0].bytes[4], &x, &y, &type, &st, &ident, &angle);
    CHECK_EQ(st, TB710FU_MT2_STATE_START);
    mt2_contact(&contacts[0], 3u, 1u, 1060u, 920u);
    CHECK_EQ(tb710fu_pogo_tp_is_pure_move(&state, contacts, 1u, 0u), 1);
    CHECK_EQ(tb710fu_pogo_tp_is_pure_move(&state, contacts, 1u, 1u), 0);
    mt2_contact(&contacts[1], 7u, 1u, 2000u, 1400u);
    CHECK_EQ(tb710fu_pogo_tp_is_pure_move(&state, contacts, 2u, 0u), 0);
    mt2_contact(&contacts[0], 3u, 0u, 0u, 0u);
    CHECK_EQ(tb710fu_pogo_tp_is_pure_move(&state, contacts, 1u, 0u), 0);

    /* Last valid ACTIVE position at (1060,920); Tip=0 with (0,0) freezes STOP there. */
    mt2_contact(&contacts[0], 3u, 1u, 1060u, 920u);
    CHECK_EQ(tb710fu_pogo_tp_feed(&state, t0 + 8000000ull, contacts, 1u, 0u, reports), 1u);
    mt2_decode_finger(&reports[0].bytes[4], &last_x, &last_y, &type, &st, &ident, &angle);
    CHECK_EQ(st, TB710FU_MT2_STATE_ACTIVE);
    mt2_contact(&contacts[0], 3u, 0u, 0u, 0u);
    n = tb710fu_pogo_tp_feed(&state, t0 + 9000000ull, contacts, 1u, 0u, reports);
    CHECK_EQ(n, 2u);
    mt2_decode_finger(&reports[0].bytes[4], &x, &y, &type, &st, &ident, &angle);
    CHECK_EQ(st, TB710FU_MT2_STATE_STOP);
    CHECK_EQ(x, last_x);
    CHECK_EQ(y, last_y);
}

static void test_pogo_gestures(void)
{
    struct tb710fu_pogo_motion pad = {0};
    struct tb710fu_pogo_delta d;
    int8_t id[] = {1, 3, 6, 15};
    int32_t x[] = {400, 600, 800, 1000}, y[] = {500, 500, 500, 500};
    uint8_t report[5];
    const unsigned all = POGO_PINCH | POGO_THREE_X | POGO_THREE_Y | POGO_FOUR_X | POGO_FOUR_Y;
    const uint8_t pan[] = {0x05, 0x0c, 0x0a, 0x38, 0x02, 0x95, 1, 0x81, 6};
    CHECK_EQ(tb710fu_hid_report_bits(tb710fu_hid_pogo_mouse_descriptor,
                                   tb710fu_hid_pogo_mouse_descriptor_bytes, 0u), 40u);
    CHECK(contains_bytes(tb710fu_hid_pogo_mouse_descriptor,
                         tb710fu_hid_pogo_mouse_descriptor_bytes, pan, sizeof(pan)));
    CHECK_EQ(tb710fu_hid_pogo_mouse_report(7, -1, 2, -3, 4, report, 4), 0u);
    CHECK_EQ(tb710fu_hid_pogo_mouse_report(7, -1, 2, -3, 4, report, sizeof(report)), 5u);
    CHECK(report[0] == 3 && report[1] == 255 && report[2] == 2 && report[3] == 253 && report[4] == 4);

    const uint32_t defaults = pogo_pack_options(all, 150, 22);
    const uint32_t noGestures = pogo_pack_options(0, 150, 22);
#define STEP(n) pogo_motion_step(&pad, (n), id, x, y, defaults, 0)
    CHECK(!STEP(1).claimed && !pad.count);
    CHECK(!STEP(2).claimed);
    CHECK(!STEP(1).claimed && pad.mode == POGO_UNTIL_UP);
    x[0] += 96;
    CHECK(STEP(1).claimed);
    x[0] -= 96;
    CHECK(STEP(2).claimed);
    CHECK(!STEP(0).claimed && !pad.count);
    (void)STEP(2);
    CHECK(!pogo_motion_step(&pad, 1, id + 1, x + 1, y + 1, defaults, 0).claimed);
    CHECK(STEP(1).claimed);
    (void)STEP(0);
    (void)STEP(2);
    x[0] = x[1] = 500; y[0] = 400; y[1] = 600;
    d = STEP(2);
    CHECK(d.claimed && !d.pan && !d.wheel && !d.zoom);
    (void)STEP(0);
    x[0] = 400; x[1] = 600; y[0] = y[1] = 500;
    (void)STEP(2);
    x[0] -= 95; x[1] += 95;
    CHECK(!pogo_motion_step(&pad, 2, id, x, y, noGestures, 0).claimed);
    x[1]++;
    d = pogo_motion_step(&pad, 2, id, x, y, noGestures, 0);
    CHECK(d.claimed && !d.pan && !d.wheel && !d.zoom);
    (void)STEP(0);
    x[0] = 400; x[1] = 600;
    (void)STEP(2);
    x[1] += 80;
    d = STEP(2);
    CHECK(d.claimed && !d.zoom && !d.pan && !d.wheel);
    x[1] -= 80;
    (void)STEP(0);
    (void)STEP(2);
    x[0] += 27; x[1] += 27;
    CHECK(!STEP(2).claimed);
    x[0]++; x[1]++; y[0] -= 56; y[1] -= 56;
    d = STEP(2);
    CHECK(d.claimed && d.pan == 1 && d.wheel == 2 && !d.zoom);
    x[0] -= 60; x[1] += 60;
    CHECK(!STEP(2).zoom);
    (void)STEP(0);
    (void)STEP(2);
    x[0] -= 55; x[1] += 55;
    d = STEP(2);
    CHECK(d.zoom == 1 && d.claimed && !d.wheel && !d.pan);
    x[0] += 55; x[1] -= 55;
    CHECK(STEP(2).zoom == -1);
    (void)STEP(0);

    for (unsigned n = 3; n <= 4; ++n) {
        (void)STEP(n);
        for (unsigned i = 0; i < n; ++i) x[i] -= 150;
        d = STEP(n);
        CHECK(d.swipeX == -1 && !d.swipeY && !d.wheel && !d.pan);
        CHECK(!STEP(n).swipeX);
        (void)STEP(2);
        y[0] += 100; y[1] += 100;
        CHECK(!STEP(2).wheel);
        (void)STEP(0);
        (void)STEP(n);
        for (unsigned i = 0; i < n; ++i) y[i] += 151;
        CHECK(STEP(n).swipeY == 1);
        (void)STEP(0);
    }
    (void)STEP(2);
    const int8_t firstId = id[0];
    const int32_t firstX = x[0], firstY = y[0];
    id[0] = id[1]; x[0] = x[1]; y[0] = y[1];
    id[1] = firstId; x[1] = firstX; y[1] = firstY;
    CHECK(!STEP(2).claimed);
    id[1] = 8;
    CHECK(STEP(2).claimed && pad.mode == POGO_UNTIL_UP);
    pogo_motion_reset(&pad);
    (void)STEP(3);
    y[0] -= 180; y[1] -= 180; y[2] -= 180;
    CHECK(!pogo_motion_step(&pad, 3, id, x, y, pogo_pack_options(POGO_FOUR_Y, 150, 22), 0).swipeY);
    (void)STEP(0);
    (void)STEP(2);
    y[0] -= 60; y[1] -= 60;
    CHECK(!pogo_motion_step(&pad, 2, id, x, y, defaults, 1).wheel);
    CHECK(pad.mode == POGO_UNTIL_UP);
#undef STEP
}

static void test_pogo_scroll_speed(void)
{
    struct tb710fu_pogo_motion pad = {0};
    const int8_t id[] = {1, 2, 3};
    int32_t x[] = {1000, 1200, 1400}, y[] = {1000, 1000, 1000};
    struct tb710fu_pogo_delta d;
    (void)pogo_motion_step(&pad, 2, id, x, y, 0, 0);
    y[0] -= 28; y[1] -= 28;
    CHECK(pogo_motion_step(&pad, 2, id, x, y, 0, 0).wheel == 1);
    (void)pogo_motion_step(&pad, 0, id, x, y, 0, 0);
#define SCROLL(n, px) pogo_motion_step(&pad, (n), id, x, y, pogo_pack_options(POGO_THREE_X, 150, (px)), 0)
    (void)SCROLL(2, 30);
    x[0] += 28; x[1] += 28; y[0] -= 28; y[1] -= 28;
    d = SCROLL(2, 30);
    CHECK(d.claimed && !d.pan && !d.wheel);
    x[0] += 10; x[1] += 10; y[0] -= 10; y[1] -= 10;
    d = SCROLL(2, 30);
    CHECK(d.pan == 1 && d.wheel == 1);
    y[0] -= 37; y[1] -= 37;
    CHECK(!SCROLL(2, 30).wheel);
    CHECK(!SCROLL(2, 10).wheel);  // 37/38 of a tick becomes 12/13, not two ticks.
    y[0] += 24; y[1] += 24;
    CHECK(!SCROLL(2, 10).wheel);
    y[0]++; y[1]++;
    CHECK(SCROLL(2, 10).wheel == -1);
    y[0] += 12; y[1] += 12;
    CHECK(!SCROLL(2, 10).wheel);
    (void)SCROLL(0, 10);
    (void)SCROLL(2, 10);
    y[0] += 27; y[1] += 27;
    CHECK(!SCROLL(2, 10).claimed);
    y[0]++; y[1]++;
    CHECK(SCROLL(2, 10).wheel == -2);  // new contact, no old remainder
    x[0] -= 450; x[1] -= 450; y[0] -= 450; y[1] -= 450;
    d = SCROLL(2, 8);
    CHECK(d.pan == -45 && d.wheel == 44);
    x[0] += 451; x[1] += 451;
    d = SCROLL(2, 8);
    CHECK(d.claimed && !d.pan && !d.wheel && pad.mode == POGO_UNTIL_UP);
    (void)SCROLL(0, 8);
    (void)SCROLL(3, 30);
    for (unsigned i = 0; i < 3; ++i) x[i] += 149;
    CHECK(!SCROLL(3, 30).swipeX);
    for (unsigned i = 0; i < 3; ++i) x[i]++;
    CHECK(SCROLL(3, 10).swipeX == 1);
#undef SCROLL
}

static void test_pogo_trackpad_ts21_wrap(void)
{
    /* The 21-bit ms timestamp wraps every 0x200000 ms (~34.95 min).  A plain
     * signed subtraction of the masked values sees the wrap as a backwards
     * jump and pins the timestamp to the +1 ms fallback forever. */
    struct tb710fu_pogo_tp_state state;
    struct tb710fu_pogo_tp_contact contacts[1];
    struct tb710fu_pogo_tp_report reports[TB710FU_POGO_TP_MAX_REPORTS];
    uint64_t t = 1000000000ull;
    unsigned n;

    tb710fu_pogo_tp_init(&state);
    /* Establish epoch_ns at t via an empty frame (no contact, no button). */
    CHECK_EQ(tb710fu_pogo_tp_feed(&state, t, NULL, 0u, 0u, reports), 0u);
    mt2_contact(&contacts[0], 3u, 1u, 1000u, 900u);
    /* First touch lands 3 ms before the wrap. */
    n = tb710fu_pogo_tp_feed(&state, t + (0x1FFFFFull - 3u) * 1000000ull,
                             contacts, 1u, 0u, reports);
    CHECK_EQ(n, 1u);
    CHECK_EQ(mt_header_ts21(reports[0].bytes), 0x1FFFFCu);

    /* +8 ms crosses the wrap: ts21 must be 4, not a +1 ms fallback. */
    mt2_contact(&contacts[0], 3u, 1u, 1200u, 900u);
    n = tb710fu_pogo_tp_feed(&state, t + (0x200000ull + 5u) * 1000000ull,
                             contacts, 1u, 0u, reports);
    CHECK_EQ(n, 1u);
    CHECK_EQ(mt_header_ts21(reports[0].bytes), 5u);

    /* Subsequent frames stay on real time after the wrap. */
    mt2_contact(&contacts[0], 3u, 1u, 1400u, 900u);
    n = tb710fu_pogo_tp_feed(&state, t + (0x200000ull + 21u) * 1000000ull,
                             contacts, 1u, 0u, reports);
    CHECK_EQ(n, 1u);
    CHECK_EQ(mt_header_ts21(reports[0].bytes), 21u);

    /* A long idle gap (> half the 21-bit range) also resyncs to target_ms. */
    mt2_contact(&contacts[0], 3u, 1u, 1600u, 900u);
    n = tb710fu_pogo_tp_feed(&state, t + (0x200000ull + 21u + 1200000ull) * 1000000ull,
                             contacts, 1u, 0u, reports);
    CHECK_EQ(n, 1u);
    CHECK_EQ(mt_header_ts21(reports[0].bytes), (21u + 1200000u) & 0x1FFFFFu);
}

int main(void)
{
    test_backlight_panel();
    test_geni();
    test_nvt();
    test_nvt_resume_recovery();
    test_tracker();
    test_pen_raw_edges();
    test_pen_switch_only();
    test_pen_switches();
    test_pen_motion();
    test_pen_quiet();
    test_touch_slots();
    test_hid();
    test_pogo_gestures();
    test_pogo_scroll_speed();
    test_input_bootargs();
    test_spmi_and_keys();
    test_firmware();
    test_nvt_download();
    test_pogo_keyboard_descriptor();
    test_pogo_key_state_machine();
    test_pogo_trackpad_descriptor();
    test_pogo_trackpad_reports();
    test_pogo_trackpad_ts21_wrap();
    test_pogo_trackpad_features();
    test_pogo_trackpad_curve_scale();
    test_pogo_trackpad_pure_move_and_freeze();
    test_pogo_led();
    test_nvt_pen();
    test_cps8601();

    if (g_failures) {
        printf("FAILED %d of %d checks\n", g_failures, g_checks);
        return 1;
    }
    printf("PASS %d checks\n", g_checks);
    return 0;
}
