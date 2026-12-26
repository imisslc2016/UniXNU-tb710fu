/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* See Tb710fuHid.h for the layouts this implements. */

#include "Tb710fuHid.h"

#include <string.h>

#define HID_USAGE_PAGE          0x05u
#define HID_USAGE               0x09u
#define HID_COLLECTION          0xA1u
#define HID_END_COLLECTION      0xC0u
#define HID_LOGICAL_MIN         0x15u
#define HID_LOGICAL_MAX         0x25u /* or 0x26 with two bytes */
#define HID_REPORT_SIZE         0x75u
#define HID_REPORT_COUNT        0x95u
#define HID_INPUT               0x81u

#define HID_PAGE_DIGITIZER      0x0Du
#define HID_PAGE_DESKTOP        0x01u
#define HID_PAGE_CONSUMER       0x0Cu
#define HID_PAGE_BUTTON         0x09u

#define DIGITIZER_TOUCH_SCREEN  0x04u
#define DIGITIZER_FINGER        0x22u
#define DIGITIZER_TIP_SWITCH    0x42u
#define DIGITIZER_TOUCH_VALID   0x47u
#define DIGITIZER_CONTACT_ID    0x51u
#define DIGITIZER_CONTACT_COUNT 0x54u
#define DESKTOP_X               0x30u
#define DESKTOP_Y               0x31u
#define DESKTOP_KEYBOARD        0x06u
#define CONSUMER_CONTROL        0x01u
#define CONSUMER_POWER          0x30u
#define CONSUMER_VOLUME_UP      0xE9u
#define CONSUMER_VOLUME_DOWN    0xEAu

#define INPUT_DATA_VAR_ABS      0x02u
#define INPUT_CONST_VAR_ABS     0x03u

#define PEN_TIP                 (1u << 0)
#define PEN_PRIMARY             (1u << 5)

/* Native macOS 27.3 ten-finger Touch Screen collection (matches UniXNU
 * NativeHidInput.cpp): Tip Switch (0x42), Touch Valid / Confidence (0x47),
 * Contact Identifier (0x51), normalized X/Y (0..32767), trailing Contact Count
 * (0x54). Without Touch Valid=1, IOHIDEventDriver treats contacts as palm. */
#define FINGER_COLLECTION                                                        \
    HID_USAGE, DIGITIZER_FINGER,                                                 \
    HID_COLLECTION, 0x02,                     /* Logical */                      \
      HID_USAGE, DIGITIZER_TIP_SWITCH,                                           \
      HID_LOGICAL_MIN, 0x00,                                                     \
      HID_LOGICAL_MAX, 0x01,                                                     \
      HID_REPORT_SIZE, 1,                                                        \
      HID_REPORT_COUNT, 1,                                                       \
      HID_INPUT, INPUT_DATA_VAR_ABS,                                             \
      HID_USAGE, DIGITIZER_TOUCH_VALID,                                          \
      HID_INPUT, INPUT_DATA_VAR_ABS,                                             \
      HID_REPORT_SIZE, 6,                                                        \
      HID_REPORT_COUNT, 1,                                                       \
      HID_INPUT, INPUT_CONST_VAR_ABS,                                            \
      HID_USAGE, DIGITIZER_CONTACT_ID,                                           \
      HID_REPORT_SIZE, 8,                                                        \
      HID_REPORT_COUNT, 1,                                                       \
      HID_LOGICAL_MIN, 0x00,                                                     \
      0x26, 0xFF, 0x00,                       /* Logical Maximum 255 */          \
      HID_INPUT, INPUT_DATA_VAR_ABS,                                             \
      HID_USAGE_PAGE, HID_PAGE_DESKTOP,                                          \
      HID_USAGE, DESKTOP_X,                                                      \
      HID_LOGICAL_MIN, 0x00,                                                     \
      0x26, 0xFF, 0x7F,                       /* Logical Maximum 32767 */        \
      HID_REPORT_SIZE, 16,                                                       \
      HID_REPORT_COUNT, 1,                                                       \
      HID_INPUT, INPUT_DATA_VAR_ABS,                                             \
      HID_USAGE, DESKTOP_Y,                                                      \
      HID_INPUT, INPUT_DATA_VAR_ABS,                                             \
      HID_USAGE_PAGE, HID_PAGE_DIGITIZER,                                        \
    HID_END_COLLECTION

const uint8_t tb710fu_hid_touch_descriptor[] = {
    HID_USAGE_PAGE, HID_PAGE_DIGITIZER,
    HID_USAGE, DIGITIZER_TOUCH_SCREEN,
    HID_COLLECTION, 0x01,                        /* Application */
    0x85, TB710FU_HID_TOUCH_REPORT_ID,           /* Report ID 3 */

    FINGER_COLLECTION, FINGER_COLLECTION, FINGER_COLLECTION, FINGER_COLLECTION,
    FINGER_COLLECTION, FINGER_COLLECTION, FINGER_COLLECTION, FINGER_COLLECTION,
    FINGER_COLLECTION, FINGER_COLLECTION,

    HID_USAGE, DIGITIZER_CONTACT_COUNT,
    HID_REPORT_SIZE, 8,
    HID_REPORT_COUNT, 1,
    HID_LOGICAL_MIN, 0x00,
    0x26, 0xFF, 0x00,                            /* Logical Maximum 255 */
    HID_INPUT, INPUT_DATA_VAR_ABS,
    HID_END_COLLECTION,
};
const uint8_t tb710fu_hid_keys_descriptor[] = {
    /* Primary usage must be Keyboard (1,6): on 26C5035r the only personality
     * declaring (0x0C,0x01) is "Peppy Touch Display" gated on Transport=FIFO.
     * "HID Keyboard Driver" matches (1,6) and handles Consumer-page media keys. */
    HID_USAGE_PAGE, HID_PAGE_DESKTOP,
    HID_USAGE, DESKTOP_KEYBOARD,
    HID_COLLECTION, 0x01,                        /* Application */
    HID_USAGE_PAGE, HID_PAGE_CONSUMER,
    HID_USAGE, CONSUMER_CONTROL,
    HID_COLLECTION, 0x02,                        /* Logical */
    HID_USAGE, CONSUMER_POWER,
    HID_USAGE, CONSUMER_VOLUME_UP,
    HID_USAGE, CONSUMER_VOLUME_DOWN,
    HID_LOGICAL_MIN, 0x00,
    HID_LOGICAL_MAX, 0x01,
    HID_REPORT_SIZE, 1,
    HID_REPORT_COUNT, 3,
    HID_INPUT, INPUT_DATA_VAR_ABS,
    HID_REPORT_SIZE, 5,
    HID_REPORT_COUNT, 1,
    HID_INPUT, INPUT_CONST_VAR_ABS,
    HID_END_COLLECTION,                          /* Logical, consumer */
    HID_END_COLLECTION,
};

const uint8_t tb710fu_hid_pointer_descriptor[] = {
    /* Absolute desktop pointer (Mouse 0x01/0x02): left button (1 bit) + 7 pad +
     * absolute X/Y (16-bit each, 0..32767) = 5 bytes, no Report ID. Matches
     * AppleUserHIDDrivers Mouse/Pointer personality on macOS 27.3. */
    HID_USAGE_PAGE, HID_PAGE_DESKTOP,
    HID_USAGE, 0x02u,                            /* Mouse */
    HID_COLLECTION, 0x01u,                       /* Application */
    HID_USAGE, 0x01u,                            /* Pointer */
    HID_COLLECTION, 0x00u,                       /* Physical */
    HID_USAGE_PAGE, 0x09u,                       /* Button */
    HID_USAGE, 0x01u,                            /* Button 1 (Left) */
    HID_LOGICAL_MIN, 0x00u,
    HID_LOGICAL_MAX, 0x01u,
    HID_REPORT_SIZE, 1u,
    HID_REPORT_COUNT, 1u,
    HID_INPUT, INPUT_DATA_VAR_ABS,
    HID_REPORT_SIZE, 7u,
    HID_REPORT_COUNT, 1u,
    HID_INPUT, INPUT_CONST_VAR_ABS,
    HID_USAGE_PAGE, HID_PAGE_DESKTOP,
    HID_USAGE, DESKTOP_X,
    HID_USAGE, DESKTOP_Y,
    HID_LOGICAL_MIN, 0x00u,
    0x26u, 0xFFu, 0x7Fu,                         /* Logical Maximum 32767 */
    HID_REPORT_SIZE, 16u,
    HID_REPORT_COUNT, 2u,
    HID_INPUT, INPUT_DATA_VAR_ABS,
    HID_END_COLLECTION,
    HID_END_COLLECTION,
};

const uint8_t tb710fu_hid_pen_descriptor[] = {
    /* Active Stylus Digitizer (0x0D/0x02 Pen -> 0x20 Stylus), Report ID 4, 9-byte payload:
     * byte 0: Tip, Barrel, SecBarrel, Invert, InRange, Button 1, 2 pad
     * bytes 1-2: X (0..32000, physical 0..2400 in 0.1mm)
     * bytes 3-4: Y (0..20000, physical 0..1500 in 0.1mm)
     * bytes 5-6: Tip Pressure (0x30, 0..4095)
     * byte 7: X Tilt (0x3D, -60..60 deg)
     * byte 8: Y Tilt (0x3E, -60..60 deg) */
    HID_USAGE_PAGE, HID_PAGE_DIGITIZER,
    HID_USAGE, 0x02u,                            /* Pen */
    HID_COLLECTION, 0x01u,                       /* Application */
    0x85u, TB710FU_HID_PEN_REPORT_ID,            /* Report ID 4 */
    HID_USAGE, 0x20u,                            /* Stylus */
    HID_COLLECTION, 0x00u,                       /* Physical */
    HID_USAGE, 0x42u,                            /* Tip Switch */
    HID_USAGE, 0x44u,                            /* Barrel Switch */
    HID_USAGE, 0x5Au,                            /* Secondary Barrel Switch */
    HID_USAGE, 0x3Cu,                            /* Invert */
    HID_USAGE, 0x32u,                            /* In Range */
    HID_LOGICAL_MIN, 0x00u,
    HID_LOGICAL_MAX, 0x01u,
    HID_REPORT_SIZE, 1u,
    HID_REPORT_COUNT, 5u,
    HID_INPUT, INPUT_DATA_VAR_ABS,
    /* Keep the desktop primary button and the digitizer contact in the
     * same stylus sample. A separate mouse report would have its own
     * position, click ordering and release lifetime. */
    HID_USAGE_PAGE, HID_PAGE_BUTTON,
    HID_USAGE, 0x01u,                            /* Primary button */
    HID_REPORT_COUNT, 1u,
    HID_INPUT, INPUT_DATA_VAR_ABS,
    HID_REPORT_SIZE, 2u,
    HID_INPUT, INPUT_CONST_VAR_ABS,
    HID_USAGE_PAGE, HID_PAGE_DESKTOP,
    0x55u, 0x0Eu,                                /* Unit Exponent (-2: 0.1 mm) */
    0x65u, 0x11u,                                /* Unit (cm) */
    HID_USAGE, DESKTOP_X,
    HID_LOGICAL_MIN, 0x00u,
    0x26u, 0x00u, 0x7Du,                         /* Logical Maximum 32000 */
    0x35u, 0x00u,                                /* Physical Minimum 0 */
    0x46u, 0x60u, 0x09u,                         /* Physical Maximum 2400 (240.0 mm) */
    HID_REPORT_SIZE, 16u,
    HID_REPORT_COUNT, 1u,
    HID_INPUT, INPUT_DATA_VAR_ABS,
    HID_USAGE, DESKTOP_Y,
    0x26u, 0x20u, 0x4Eu,                         /* Logical Maximum 20000 */
    0x46u, 0xDCu, 0x05u,                         /* Physical Maximum 1500 (150.0 mm) */
    HID_INPUT, INPUT_DATA_VAR_ABS,
    HID_USAGE_PAGE, HID_PAGE_DIGITIZER,
    0x55u, 0x00u,                                /* Unit Exponent (0) */
    0x65u, 0x00u,                                /* Unit (None) */
    HID_USAGE, 0x30u,                            /* Tip Pressure */
    0x26u, 0xFFu, 0x0Fu,                         /* Logical Maximum 4095 */
    0x45u, 0x00u,                                /* Physical Maximum 0 */
    HID_REPORT_SIZE, 16u,
    HID_REPORT_COUNT, 1u,
    HID_INPUT, INPUT_DATA_VAR_ABS,
    HID_USAGE, 0x3Du,                            /* X Tilt */
    HID_USAGE, 0x3Eu,                            /* Y Tilt */
    0x15u, 0xC4u,                                /* Logical Minimum -60 */
    0x25u, 0x3Cu,                                /* Logical Maximum 60 */
    0x35u, 0xC4u,                                /* Physical Minimum -60 */
    0x45u, 0x3Cu,                                /* Physical Maximum 60 */
    0x65u, 0x14u,                                /* Unit (Degrees) */
    HID_REPORT_SIZE, 8u,
    HID_REPORT_COUNT, 2u,
    HID_INPUT, INPUT_DATA_VAR_ABS,
    HID_END_COLLECTION,
    HID_END_COLLECTION,
};

const uint8_t tb710fu_hid_pogo_mouse_descriptor[] = {
    /* Relative Mouse + Wheel for Pogo Touchpad (4 bytes, no Report ID):
     * byte 0: Left(bit0), Right(bit1), 6 pad
     * byte 1: rel X (-127..127)
     * byte 2: rel Y (-127..127)
     * byte 3: rel Wheel (-127..127) */
    HID_USAGE_PAGE, HID_PAGE_DESKTOP,
    HID_USAGE, 0x02u,                            /* Mouse */
    HID_COLLECTION, 0x01u,                       /* Application */
    HID_USAGE, 0x01u,                            /* Pointer */
    HID_COLLECTION, 0x00u,                       /* Physical */
    HID_USAGE_PAGE, 0x09u,                       /* Button */
    0x19u, 0x01u,                                /* Usage Minimum (Button 1) */
    0x29u, 0x02u,                                /* Usage Maximum (Button 2) */
    HID_LOGICAL_MIN, 0x00u,
    HID_LOGICAL_MAX, 0x01u,
    HID_REPORT_SIZE, 1u,
    HID_REPORT_COUNT, 2u,
    HID_INPUT, INPUT_DATA_VAR_ABS,
    HID_REPORT_SIZE, 6u,
    HID_REPORT_COUNT, 1u,
    HID_INPUT, INPUT_CONST_VAR_ABS,
    HID_USAGE_PAGE, HID_PAGE_DESKTOP,
    HID_USAGE, DESKTOP_X,
    HID_USAGE, DESKTOP_Y,
    HID_USAGE, 0x38u,                            /* Wheel */
    0x15u, 0x81u,                                /* Logical Minimum -127 */
    0x25u, 0x7Fu,                                /* Logical Maximum 127 */
    HID_REPORT_SIZE, 8u,
    HID_REPORT_COUNT, 3u,
    HID_INPUT, 0x06u,                            /* Data, Var, Rel */
    HID_END_COLLECTION,
    HID_END_COLLECTION,
};

const unsigned tb710fu_hid_touch_descriptor_bytes =
    (unsigned)(sizeof(tb710fu_hid_touch_descriptor) / sizeof(tb710fu_hid_touch_descriptor[0]));
const unsigned tb710fu_hid_keys_descriptor_bytes =
    (unsigned)(sizeof(tb710fu_hid_keys_descriptor) / sizeof(tb710fu_hid_keys_descriptor[0]));
const unsigned tb710fu_hid_pointer_descriptor_bytes =
    (unsigned)(sizeof(tb710fu_hid_pointer_descriptor) / sizeof(tb710fu_hid_pointer_descriptor[0]));
const unsigned tb710fu_hid_pen_descriptor_bytes =
    (unsigned)(sizeof(tb710fu_hid_pen_descriptor) / sizeof(tb710fu_hid_pen_descriptor[0]));
const unsigned tb710fu_hid_pogo_mouse_descriptor_bytes =
    (unsigned)(sizeof(tb710fu_hid_pogo_mouse_descriptor) / sizeof(tb710fu_hid_pogo_mouse_descriptor[0]));

/* ---- bit writer ---- */

struct bit_writer {
    uint8_t *report;
    size_t bytes;
    unsigned bit;
    int overflow;
};

static void put_bits(struct bit_writer *writer, uint32_t value, unsigned bits)
{
    unsigned i;

    for (i = 0u; i < bits; ++i) {
        const unsigned index = writer->bit >> 3;
        const unsigned offset = writer->bit & 7u;

        if (index >= writer->bytes) {
            writer->overflow = 1;
            return;
        }
        if ((value >> i) & 1u) writer->report[index] |= (uint8_t)(1u << offset);
        writer->bit++;
    }
}

/* ---- report writers ---- */

unsigned tb710fu_hid_touch_report(const struct tb710fu_hid_contact *contacts, unsigned count,
                                  uint8_t *report, size_t bytes)
{
    struct bit_writer writer;
    unsigned i;

    if (!report || bytes < TB710FU_HID_TOUCH_BYTES) return 0;
    if (count > TB710FU_HID_TOUCH_MAX_CONTACTS) return 0;
    if (count != 0u && !contacts) return 0;
    memset(report, 0, bytes);
    report[0] = TB710FU_HID_TOUCH_REPORT_ID;
    writer.report = report + 1u;
    writer.bytes = bytes - 1u;
    writer.bit = 0u;
    writer.overflow = 0;

    for (i = 0u; i < TB710FU_HID_TOUCH_MAX_CONTACTS; ++i) {
        const struct tb710fu_hid_contact *contact = i < count ? &contacts[i] : NULL;
        uint16_t x, y;
        uint32_t flags;

        if (!contact || (contact->id == 0u && !contact->active)) {
            put_bits(&writer, 0u, 8u);
            put_bits(&writer, 0u, 8u);
            put_bits(&writer, 0u, 16u);
            put_bits(&writer, 0u, 16u);
            continue;
        }
        x = contact->x > TB710FU_HID_TOUCH_NORM_MAX ? TB710FU_HID_TOUCH_NORM_MAX : contact->x;
        y = contact->y > TB710FU_HID_TOUCH_NORM_MAX ? TB710FU_HID_TOUCH_NORM_MAX : contact->y;
        flags = contact->active == TB710FU_TOUCH_CANCELLED ? 0u :
                (contact->active ? 0x03u : 0x02u); /* bit0=TipSwitch, bit1=TouchValid */
        put_bits(&writer, flags, 2u);
        put_bits(&writer, 0u, 6u);
        put_bits(&writer, contact->id, 8u);
        put_bits(&writer, (uint32_t)x, 16u);
        put_bits(&writer, (uint32_t)y, 16u);
    }
    put_bits(&writer, count, 8u);
    if (writer.overflow || writer.bit != TB710FU_HID_TOUCH_PAYLOAD_BYTES * 8u) return 0;
    return TB710FU_HID_TOUCH_BYTES;
}

unsigned tb710fu_hid_key_report(unsigned keys, uint8_t *report, size_t bytes)
{
    if (!report || bytes < TB710FU_HID_KEY_BYTES) return 0;
    report[0] = (uint8_t)(keys & 0x7u);
    return TB710FU_HID_KEY_BYTES;
}

unsigned tb710fu_hid_pointer_report(int down, uint16_t x, uint16_t y,
                                    uint8_t *report, size_t bytes)
{
    if (!report || bytes < TB710FU_HID_POINTER_BYTES) return 0;
    if (x > TB710FU_HID_POINTER_MAX) x = TB710FU_HID_POINTER_MAX;
    if (y > TB710FU_HID_POINTER_MAX) y = TB710FU_HID_POINTER_MAX;
    report[0] = down ? 1u : 0u;
    report[1] = (uint8_t)(x & 0xFFu);
    report[2] = (uint8_t)(x >> 8);
    report[3] = (uint8_t)(y & 0xFFu);
    report[4] = (uint8_t)(y >> 8);
    return TB710FU_HID_POINTER_BYTES;
}

unsigned tb710fu_hid_pen_report(int in_range, int tip, int barrel1, int barrel2,
                                uint16_t x, uint16_t y, uint16_t pressure,
                                int8_t tilt_x, int8_t tilt_y,
                                uint8_t *report, size_t bytes)
{
    uint8_t flags = 0u;

    if (!report || bytes < TB710FU_HID_PEN_BYTES) return 0;
    if (x > 32000u) x = 32000u;
    if (y > 20000u) y = 20000u;
    if (pressure > 4095u) pressure = 4095u;
    if (tilt_x > 60) tilt_x = 60;
    if (tilt_x < -60) tilt_x = -60;
    if (tilt_y > 60) tilt_y = 60;
    if (tilt_y < -60) tilt_y = -60;

    if (in_range) {
        flags |= (1u << 4);
        if (tip) flags |= PEN_TIP | PEN_PRIMARY;
        if (barrel1) flags |= (1u << 1);
        if (barrel2) flags |= (1u << 2);
    }
    if (!(flags & PEN_TIP)) pressure = 0;

    report[0] = TB710FU_HID_PEN_REPORT_ID;
    report[1] = flags;
    report[2] = (uint8_t)(x & 0xFFu);
    report[3] = (uint8_t)(x >> 8);
    report[4] = (uint8_t)(y & 0xFFu);
    report[5] = (uint8_t)(y >> 8);
    report[6] = (uint8_t)(pressure & 0xFFu);
    report[7] = (uint8_t)(pressure >> 8);
    report[8] = (uint8_t)tilt_x;
    report[9] = (uint8_t)tilt_y;
    return TB710FU_HID_PEN_BYTES;
}

int tb710fu_hid_pen_deliver(struct tb710fu_pen_delivery *state, const uint8_t *report,
                            int synthetic, tb710fu_pen_writer write_pen, void *ctx)
{
    uint8_t stable[TB710FU_HID_PEN_BYTES];
    uint8_t anchor = 0;
    int was_down, down;
    unsigned pressure;
    if (!state || !report || !write_pen || report[0] != TB710FU_HID_PEN_REPORT_ID) return 0;
    /* If this sample still shows the switch up, the sample itself can
     * complete the release. Otherwise deliver the missing edge before
     * deduplication, at the last accepted location. Never replay a press. */
    if (state->pending_up & report[1]) {
        uint8_t release[TB710FU_HID_PEN_BYTES];
        memcpy(release, state->last, sizeof(release));
        release[1] &= (uint8_t)~state->pending_up;
        /* pending_up tracks only the three physical switches. Button 1
         * follows the tip even when a rejected edge needs recovery. */
        if (!(release[1] & PEN_TIP)) {
            release[1] = (uint8_t)(release[1] & ~PEN_PRIMARY);
            release[6] = release[7] = 0u;
        }
        if (!write_pen(ctx, release, 1)) goto rejected;
        memcpy(state->last, release, sizeof(release));
        if (!(release[1] & PEN_TIP)) state->light_anchor = 0;
        state->pending_up = 0u;
    }
    /* At 2x, 20 raw units correspond to one logical display point.
     * Reject sub-point jitter only at the start of a feather-light tap.
     * Preserve every pressure/tilt sample. Once a stroke starts, do not
     * re-anchor it even if pressure drops near the end. */
    was_down = (state->last[1] & PEN_TIP) != 0;
    down = (report[1] & PEN_TIP) != 0;
    pressure = report[6] | ((unsigned)report[7] << 8);
    if (down && pressure && pressure <= TB710FU_PEN_LIGHT_PRESSURE) {
        if (!was_down) {
            anchor = 1;
        } else if (state->light_anchor) {
            int dx = (report[2] | (report[3] << 8)) - (state->last[2] | (state->last[3] << 8));
            int dy = (report[4] | (report[5] << 8)) - (state->last[4] | (state->last[5] << 8));
            anchor = dx >= -20 && dx <= 20 && dy >= -20 && dy <= 20 && dx*dx + dy*dy <= 400;
        }
    }
    /* A returning hover may be several points away. Complete the button-up
     * at the last accepted contact. The next hover reports fresh coordinates. */
    if (was_down && (!down || anchor)) {
        memcpy(stable, report, sizeof(stable));
        memcpy(stable + 2, state->last + 2, 4);
        report = stable;
    }
    if (!memcmp(state->last, report, sizeof(state->last))) return 1;
    if (!write_pen(ctx, report, synthetic)) goto rejected;
    memcpy(state->last, report, sizeof(state->last));
    state->light_anchor = anchor;
    state->pending_up = 0u;
    return 1;

rejected:
    state->pending_up |= (uint8_t)(state->last[1] & ~report[1] & 7u);
    return 0;
}

int tb710fu_hid_pen_switches(struct tb710fu_pen_delivery *state, int barrel1, int barrel2,
                             tb710fu_pen_writer write_pen, void *ctx)
{
    uint8_t report[TB710FU_HID_PEN_BYTES];
    if (!state || !write_pen) return 0;
    if (!(state->last[1] & 0x10u)) return 1;
    /* Retain the accepted position and tilt. A zero-filled tail must not
     * move a drag to the origin. Use the normal rejected-release recovery. */
    memcpy(report, state->last, sizeof(report));
    report[1] = (uint8_t)(0x10u | (barrel1 ? 2u : 0u) | (barrel2 ? 4u : 0u));
    report[6] = report[7] = 0;
    return tb710fu_hid_pen_deliver(state, report, 1, write_pen, ctx);
}

unsigned tb710fu_hid_pogo_mouse_report(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel,
                                       uint8_t *report, size_t bytes)
{
    if (!report || bytes < TB710FU_HID_POGO_MOUSE_BYTES) return 0;
    report[0] = buttons & 0x03u;
    report[1] = (uint8_t)dx;
    report[2] = (uint8_t)dy;
    report[3] = (uint8_t)wheel;
    return TB710FU_HID_POGO_MOUSE_BYTES;
}

/* ---- descriptor interpreter (host tests and the probe's self-check) ---- */

struct hid_state {
    unsigned report_id;
    unsigned report_size;
    unsigned report_count;
    unsigned logical_max;
    int has_count;
    int has_size;
    int in_collection;
    unsigned bits;
};

unsigned tb710fu_hid_report_bits(const uint8_t *descriptor, size_t bytes, unsigned report_id)
{
    struct hid_state state;
    size_t offset = 0;

    if (!descriptor || bytes == 0u) return 0;
    memset(&state, 0, sizeof(state));
    state.report_id = 0u; /* descriptors without a report id report to id 0 */

    while (offset < bytes) {
        const uint8_t prefix = descriptor[offset];
        unsigned size;
        unsigned value = 0u;
        size_t payload;

        if (prefix == 0xFEu) {
            /* long item: skip its declared payload */
            const unsigned length = offset + 1u < bytes ? descriptor[offset + 1] : 0u;
            offset += 3u + length;
            continue;
        }
        size = prefix & 0x3u;
        if (size == 3u) size = 4u;
        payload = (size_t)size;
        if (offset + 1u + payload > bytes) return 0;
        switch (size) {
        case 1u: value = descriptor[offset + 1u]; break;
        case 2u: value = (unsigned)descriptor[offset + 1u] |
                         ((unsigned)descriptor[offset + 2u] << 8); break;
        case 4u: value = (unsigned)descriptor[offset + 1u] |
                         ((unsigned)descriptor[offset + 2u] << 8) |
                         ((unsigned)descriptor[offset + 3u] << 16) |
                         ((unsigned)descriptor[offset + 4u] << 24); break;
        default: value = 0u; break;
        }

        switch (prefix & 0xFCu) {
        case 0x84u: /* Report ID */
            state.report_id = value;
            break;
        case 0x74u: /* Report Size */
            state.report_size = value;
            state.has_size = 1;
            break;
        case 0x94u: /* Report Count */
            state.report_count = value;
            state.has_count = 1;
            break;
        case 0x24u: /* Logical Maximum */
            state.logical_max = value;
            break;
        case 0xA0u: /* Collection */
            state.in_collection = 1;
            break;
        case 0xC0u: /* End Collection */
            state.in_collection = 0;
            break;
        case 0x80u: /* Input */
            if (state.report_id == report_id) {
                if (!state.has_size || !state.has_count) return 0;
                state.bits += state.report_size * state.report_count;
            }
            break;
        default:
            break;
        }
        offset += 1u + payload;
    }
    return state.bits;
}
