// SPDX-License-Identifier: GPL-3.0-only
/* Generic controllers: the HID report descriptor decides where every value is.
 * HID 1.11 item format and the Usage Tables of the USB-IF. */
#include "ready_reports.h"
#include <math.h>

enum { PAGE_DESKTOP = 0x01, PAGE_SIMULATION = 0x02, PAGE_DEVICE = 0x06, PAGE_BUTTON = 0x09, PAGE_CONSUMER = 0x0c, PAGE_FORCE = 0x0f };
enum { AXIS_X = 0x30, AXIS_Y, AXIS_Z, AXIS_RX, AXIS_RY, AXIS_RZ, AXIS_SLIDER, AXIS_DIAL, AXIS_WHEEL, USAGE_HAT = 0x39 };

#define USAGES 64
#define ITEMS  160

typedef struct {
    uint32_t usage;       /* page << 16 | usage */
    uint16_t bit;
    uint8_t  size, report_id, item;
    bool     is_signed, array;
    int32_t  minimum, maximum;
    uint8_t  collection;  /* application usage */
} hid_item;

typedef struct {
    uint16_t page;
    int32_t  minimum, maximum;
    uint32_t maximum_bits;  /* the maximum read as unsigned */
    uint32_t size, count;
    uint8_t  report_id;
} hid_globals;

static uint32_t axis_usage(uint32_t axis) { return PAGE_DESKTOP << 16 | axis; }

static const hid_item *find(const hid_item *items, int count, uint32_t usage) {
    for (int i = 0; i < count; i++) if (items[i].usage == usage && !items[i].array) return &items[i];
    return NULL;
}

static void add(ready_hid_plan *plan, const hid_item *item, ready_field_role role, uint32_t buttons) {
    if (!item || plan->count == READY_FIELDS) return;
    plan->fields[plan->count++] = (ready_field){
        .role = (uint8_t)role, .report_id = item->report_id, .size = item->size, .is_signed = item->is_signed,
        .bit = item->bit, .minimum = item->minimum, .maximum = item->maximum, .buttons = buttons,
    };
}

static int bits_of(const hid_item *item) {
    int64_t range = (int64_t)item->maximum - item->minimum;
    int bits = 0;
    while (range > 0) { bits++; range >>= 1; }
    return bits;
}

/* The three orders found in practice. Anything else is for the profile's remap. */
static uint32_t linear_button(unsigned usage) {      /* XInput order, as in the mapper */
    static const uint32_t map[] = { READY_BUTTON_SOUTH, READY_BUTTON_EAST, READY_BUTTON_WEST, READY_BUTTON_NORTH,
        READY_BUTTON_L1, READY_BUTTON_R1, READY_BUTTON_BACK, READY_BUTTON_START, READY_BUTTON_L3, READY_BUTTON_R3,
        READY_BUTTON_GUIDE, READY_BUTTON_SHARE };
    return usage >= 1 && usage <= sizeof(map) / sizeof(*map) ? map[usage - 1] : 0;
}
static uint32_t android_button(unsigned usage) {     /* Android and Xbox over Bluetooth */
    static const uint32_t map[] = { READY_BUTTON_SOUTH, READY_BUTTON_EAST, 0, READY_BUTTON_WEST, READY_BUTTON_NORTH, 0,
        READY_BUTTON_L1, READY_BUTTON_R1, 0, 0, READY_BUTTON_BACK, READY_BUTTON_START, READY_BUTTON_GUIDE,
        READY_BUTTON_L3, READY_BUTTON_R3 };
    return usage >= 1 && usage <= sizeof(map) / sizeof(*map) ? map[usage - 1] : 0;
}
static uint32_t directinput_button(unsigned usage) { /* PlayStation order; 7 and 8 are the triggers */
    static const uint32_t map[] = { READY_BUTTON_WEST, READY_BUTTON_SOUTH, READY_BUTTON_EAST, READY_BUTTON_NORTH,
        READY_BUTTON_L1, READY_BUTTON_R1, 0, 0, READY_BUTTON_BACK, READY_BUTTON_START, READY_BUTTON_L3, READY_BUTTON_R3,
        READY_BUTTON_GUIDE, READY_BUTTON_TOUCHPAD };
    return usage >= 1 && usage <= sizeof(map) / sizeof(*map) ? map[usage - 1] : 0;
}

/* What the whole descriptor says, outputs included. */
typedef struct { uint16_t largest; bool numbered, gamepad, wheel; } hid_summary;

static int parse_items(const uint8_t *d, size_t size, hid_item *items, hid_summary *about) {
    hid_globals g = {0}, stack[4];
    int depth = 0, count = 0, level = 0, item_index = 0;
    uint32_t usages[USAGES], usage_min = 0, usage_max = 0;
    int usage_count = 0;
    bool has_range = false;
    uint8_t application = 0;
    uint16_t offsets[256] = {0};

    for (size_t i = 0; i < size;) {
        uint8_t prefix = d[i++];
        if (prefix == 0xfe) {                       /* long item: skipped */
            if (i + 2 > size) break;
            i += 2u + d[i];
            continue;
        }
        unsigned length = (prefix & 3) == 3 ? 4 : prefix & 3;
        if (i + length > size) break;
        uint32_t value = 0;
        for (unsigned b = 0; b < length; b++) value |= (uint32_t)d[i + b] << (8 * b);
        i += length;
        int32_t sign = length == 1 ? (int8_t)value : length == 2 ? (int16_t)value : (int32_t)value;

        switch (prefix & 0xfc) {
        case 0x04:
            g.page = (uint16_t)value;
            if (g.page == PAGE_SIMULATION || g.page == PAGE_FORCE) about->wheel = true;
            break;
        case 0x14: g.minimum = sign; break;
        case 0x24: g.maximum = sign; g.maximum_bits = value; break;
        case 0x74: g.size = value; break;
        case 0x94: g.count = value; break;
        case 0x84: g.report_id = (uint8_t)value; break;
        case 0xa4: if (depth < 4) stack[depth++] = g; break;
        case 0xb4: if (depth > 0) g = stack[--depth]; break;
        case 0x08:
            if (length < 4) value |= (uint32_t)g.page << 16;
            if (value >> 16 == PAGE_SIMULATION || value >> 16 == PAGE_FORCE) about->wheel = true;
            if (value >= axis_usage(AXIS_SLIDER) && value <= axis_usage(AXIS_WHEEL)) about->wheel = true;
            if (usage_count < USAGES) usages[usage_count++] = value;
            break;
        case 0x18: usage_min = length == 4 ? value : (uint32_t)g.page << 16 | value; break;
        case 0x28: usage_max = length == 4 ? value : (uint32_t)g.page << 16 | value; has_range = true; break;
        case 0xa0:
            if (level++ == 0) {
                application = usage_count ? (uint8_t)usages[0] : 0;
                if (usage_count && usages[0] == axis_usage(5)) about->gamepad = true;
            }
            usage_count = 0; has_range = false;
            break;
        case 0xc0: if (level > 0) level--; usage_count = 0; has_range = false; break;
        case 0x80: {
            if (g.report_id) about->numbered = true;
            uint16_t *offset = &offsets[g.report_id];
            if (g.size == 0 || g.size > 32 * 64 || g.count > 4096 ||
                (uint64_t)*offset + (uint64_t)g.size * g.count > 8192) return count;
            /* Many pads write an unsigned 0xffff as a signed -1. */
            int64_t maximum = g.minimum >= 0 && g.maximum < 0 ? (int64_t)g.maximum_bits : g.maximum;
            if (maximum > INT32_MAX) maximum = INT32_MAX;
            for (uint32_t n = 0; n < g.count && !(value & 1) && g.size <= 32; n++) {
                uint32_t usage = 0;
                if (!(value & 2)) usage = has_range ? usage_min : usage_count ? usages[0] : 0;
                else if (n < (uint32_t)usage_count) usage = usages[n];
                else if (has_range) {
                    usage = usage_min + (n - (uint32_t)usage_count);
                    if (usage > usage_max || usage < usage_min) usage = 0;
                } else if (usage_count && g.count <= 2) usage = usages[usage_count - 1];
                if (!usage || count == ITEMS) continue;
                items[count++] = (hid_item){
                    .usage = usage, .bit = (uint16_t)(*offset + n * g.size), .size = (uint8_t)g.size,
                    .report_id = g.report_id, .item = (uint8_t)item_index, .is_signed = g.minimum < 0,
                    .array = !(value & 2), .minimum = g.minimum, .maximum = (int32_t)maximum, .collection = application,
                };
            }
            item_index++;
            *offset = (uint16_t)(*offset + g.size * g.count);
            unsigned bytes = (*offset + 7u) / 8 + (g.report_id ? 1 : 0);
            if (bytes > about->largest) about->largest = (uint16_t)bytes;
            usage_count = 0; has_range = false;
            break;
        }
        case 0x90: case 0xb0: usage_count = 0; has_range = false; break;
        default: break;
        }
    }
    return count;
}

bool ready_hid_two_sticks(const uint8_t *descriptor, size_t size, bool *gamepad_usage) {
    hid_item items[ITEMS];
    hid_summary about = {0};
    int count = parse_items(descriptor, size, items, &about), buttons = 0;
    *gamepad_usage = about.gamepad;
    if (about.wheel) return false;
    bool direction = false;
    for (int i = 0; i < count; i++) {
        unsigned page = items[i].usage >> 16, usage = items[i].usage & 0xffff;
        if (page == PAGE_BUTTON && buttons < 8) {
            int64_t many = items[i].array ? (int64_t)items[i].maximum - items[i].minimum + 1 : 1;
            buttons += many > 8 ? 8 : many < 0 ? 0 : (int)many;
        }
        if (page == PAGE_DESKTOP && (usage == USAGE_HAT || usage == 0x90)) direction = true;
    }
    const hid_item *x = find(items, count, axis_usage(AXIS_X)), *y = find(items, count, axis_usage(AXIS_Y));
    if (!x || !y || !direction || buttons < 8) return false;
    const uint32_t pairs[2][2] = { { AXIS_Z, AXIS_RZ }, { AXIS_RX, AXIS_RY } };
    for (int i = 0; i < 2; i++) {
        const hid_item *a = find(items, count, axis_usage(pairs[i][0])), *b = find(items, count, axis_usage(pairs[i][1]));
#define SAME(p) ((p)->minimum == x->minimum && (p)->maximum == x->maximum && (p)->size == x->size)
        if (a && b && SAME(y) && SAME(a) && SAME(b)) return true;
    }
    return false;
}

bool ready_hid_plan_parse(ready_hid_plan *plan, const uint8_t *descriptor, size_t size, bool xbox) {
    memset(plan, 0, sizeof(*plan));
    if (!descriptor || !size) return false;
    hid_item items[ITEMS];
    hid_summary about = {0};
    int count = parse_items(descriptor, size, items, &about);
    plan->input_size = about.largest;
    plan->numbered = about.numbered;

    const hid_item *x = find(items, count, axis_usage(AXIS_X)), *y = find(items, count, axis_usage(AXIS_Y));
    const hid_item *z = find(items, count, axis_usage(AXIS_Z)), *rz = find(items, count, axis_usage(AXIS_RZ));
    const hid_item *rx = find(items, count, axis_usage(AXIS_RX)), *ry = find(items, count, axis_usage(AXIS_RY));
    const hid_item *gas = find(items, count, PAGE_SIMULATION << 16 | 0xc4);
    const hid_item *brake = find(items, count, PAGE_SIMULATION << 16 | 0xc5);
    const hid_item *slider = find(items, count, axis_usage(AXIS_SLIDER));
    const hid_item *dial = find(items, count, axis_usage(AXIS_DIAL));
    if (!x || !y) return false;

    /* Right stick: Rx/Ry, or Z/Rz when they come right after X/Y (DualShock order). */
    bool right_is_z = !(rx && ry);
    if (rx && ry && z && rz && z->report_id == x->report_id)
        right_is_z = z->bit < rx->bit && rz->bit < rx->bit;
    const hid_item *right_x = right_is_z ? z : rx, *right_y = right_is_z ? rz : ry;
    const hid_item *left_trigger = brake, *right_trigger = gas, *combined = NULL;
    if (!brake && !gas) {
        if (right_is_z) { left_trigger = rx && ry ? rx : dial && slider ? dial : NULL;
                          right_trigger = rx && ry ? ry : dial && slider ? slider : NULL; }
        else if (z && rz) { left_trigger = z; right_trigger = rz; }
        else if (z) combined = z;                    /* XInput pads seen through DirectInput */
    }

    plan->usable = true;
    plan->axis_bits = (uint8_t)bits_of(x);
    add(plan, x, READY_FIELD_STICK0, 0);
    add(plan, y, READY_FIELD_STICK1, 0);
    add(plan, right_x, READY_FIELD_STICK2, 0);
    add(plan, right_y, READY_FIELD_STICK3, 0);
    add(plan, left_trigger, READY_FIELD_TRIGGER0, 0);
    add(plan, right_trigger, READY_FIELD_TRIGGER1, 0);
    add(plan, combined, READY_FIELD_COMBINED_TRIGGER, 0);

    unsigned buttons = 0;
    for (int i = 0; i < count; i++)
        if (items[i].usage >> 16 == PAGE_BUTTON) {
            unsigned usage = items[i].usage & 0xffff;
            if (items[i].array) usage += (unsigned)(items[i].maximum > items[i].minimum ? items[i].maximum - items[i].minimum : 0);
            if (usage <= 32 && usage > buttons) buttons = usage;
        }
    uint32_t (*order)(unsigned) = linear_button;
    if (right_is_z && (gas || brake)) order = android_button;
    else if (right_is_z && buttons >= 12) order = directinput_button;
    bool digital_triggers = order == directinput_button && !left_trigger && !right_trigger;
    for (unsigned usage = 1; usage <= 32; usage++) plan->button_map[usage] = order(usage);
    /* Guide in a report of its own: the bit of the main report stays 0 and would release it. */
    const hid_item *guide = find(items, count, PAGE_CONSUMER << 16 | 0x223);
    if (!guide) guide = find(items, count, axis_usage(0x85));
    if (guide && guide->report_id != x->report_id)
        for (unsigned usage = 1; usage <= 32; usage++)
            if (plan->button_map[usage] == READY_BUTTON_GUIDE) plan->button_map[usage] = 0;

    for (int i = 0; i < count; i++) {
        const hid_item *item = &items[i];
        unsigned page = item->usage >> 16, usage = item->usage & 0xffff;
        if (page == PAGE_BUTTON) {
            if (item->array) add(plan, item, READY_FIELD_BUTTON_ARRAY, usage);
            else if (digital_triggers && (usage == 7 || usage == 8))
                add(plan, item, usage == 7 ? READY_FIELD_DIGITAL_TRIGGER0 : READY_FIELD_DIGITAL_TRIGGER1, 0);
            else if (usage <= 32 && plan->button_map[usage]) add(plan, item, READY_FIELD_BUTTON, plan->button_map[usage]);
        } else if (page == PAGE_DESKTOP && !item->array) {
            if (usage == USAGE_HAT) add(plan, item, READY_FIELD_HAT, 0);
            else if (usage == 0x85 || usage == 0x86) add(plan, item, READY_FIELD_BUTTON, READY_BUTTON_GUIDE);
            else if (usage == 0x90) add(plan, item, READY_FIELD_BUTTON, READY_BUTTON_UP);
            else if (usage == 0x91) add(plan, item, READY_FIELD_BUTTON, READY_BUTTON_DOWN);
            else if (usage == 0x92) add(plan, item, READY_FIELD_BUTTON, READY_BUTTON_RIGHT);
            else if (usage == 0x93) add(plan, item, READY_FIELD_BUTTON, READY_BUTTON_LEFT);
        } else if (page == PAGE_CONSUMER && !item->array) {
            if (usage == 0x223) add(plan, item, READY_FIELD_BUTTON, READY_BUTTON_GUIDE);       /* AC Home */
            else if (usage == 0x224) add(plan, item, READY_FIELD_BUTTON, READY_BUTTON_BACK);   /* AC Back */
            else if (usage == 0xb2) add(plan, item, READY_FIELD_BUTTON, READY_BUTTON_SHARE);   /* Record */
            else if (xbox && usage == 0x81) add(plan, item, READY_FIELD_PADDLES, 0);           /* Elite Series 2 */
            else if (xbox && usage == 0x85) add(plan, item, READY_FIELD_PADDLE_PROFILE, 0);
        } else if (page == PAGE_DEVICE && usage == 0x20 && !item->array) {
            add(plan, item, READY_FIELD_BATTERY, xbox ? 1 : 0);
        }
    }
    return true;
}

static inline bool extract(const ready_field *field, const uint8_t *data, size_t size, int32_t *value) {
    size_t first = field->bit >> 3, last = ((size_t)field->bit + field->size - 1) >> 3;
    if (last >= size) return false;
    uint64_t word = 0;
    for (size_t i = first, shift = 0; i <= last; i++, shift += 8) word |= (uint64_t)data[i] << shift;
    word >>= field->bit & 7;
    uint32_t bits = (uint32_t)(field->size == 32 ? word : word & ((1ull << field->size) - 1));
    if (field->is_signed && field->size < 32 && bits >> (field->size - 1)) bits |= ~0u << field->size;
    *value = !field->is_signed && bits > INT32_MAX ? INT32_MAX : (int32_t)bits;
    return true;
}

static uint16_t trigger_value(int32_t value, int32_t minimum, int32_t maximum) {
    if (maximum <= minimum || value <= minimum) return 0;
    if (value >= maximum) return 65535;
    return (uint16_t)(((int64_t)value - minimum) * 65535 / ((int64_t)maximum - minimum));
}

/* False when the report has nothing known in it. */
bool ready_hid_plan_decode(const ready_hid_plan *plan, const uint8_t *report, size_t size, ready_raw *raw,
                           int *combined_trigger) {
    uint8_t id = 0;
    if (plan->numbered && size) id = report[0];
    uint32_t touched = 0, pressed = 0;
    uint8_t paddles = 0;
    bool found = false, paddles_in_use = false;

    for (int i = 0; i < plan->count; i++) {
        const ready_field *field = &plan->fields[i];
        if (field->report_id != id) continue;
        size_t header = field->report_id ? 1 : 0;
        int32_t value;
        if (size < header || !extract(field, report + header, size - header, &value)) continue;
        found = true;
        switch (field->role) {
        case READY_FIELD_STICK0: case READY_FIELD_STICK1: case READY_FIELD_STICK2: case READY_FIELD_STICK3:
            raw->stick[field->role - READY_FIELD_STICK0] = ready_axis(value, field->minimum, field->maximum);
            break;
        case READY_FIELD_TRIGGER0: case READY_FIELD_TRIGGER1:
            raw->trigger[field->role - READY_FIELD_TRIGGER0] = trigger_value(value, field->minimum, field->maximum);
            break;
        case READY_FIELD_DIGITAL_TRIGGER0: case READY_FIELD_DIGITAL_TRIGGER1:
            raw->trigger[field->role - READY_FIELD_DIGITAL_TRIGGER0] = value ? 65535 : 0;
            break;
        case READY_FIELD_COMBINED_TRIGGER:
            *combined_trigger = (int)lroundf((ready_axis(value, field->minimum, field->maximum) - 128.0f) / 127.0f * 32767.0f);
            break;
        case READY_FIELD_BUTTON:
            touched |= field->buttons;
            if (value) pressed |= field->buttons;
            break;
        case READY_FIELD_BUTTON_ARRAY: {
            for (int usage = 1; usage <= 32; usage++) touched |= plan->button_map[usage];
            int64_t usage = (int64_t)field->buttons + value - field->minimum;
            if (value >= field->minimum && value <= field->maximum && usage >= 1 && usage <= 32)
                pressed |= plan->button_map[usage];
            break;
        }
        case READY_FIELD_HAT: {
            touched |= READY_BUTTON_UP | READY_BUTTON_DOWN | READY_BUTTON_LEFT | READY_BUTTON_RIGHT;
            int64_t direction = (int64_t)value - field->minimum;
            if ((int64_t)field->maximum - field->minimum == 3) direction *= 2;
            if (value <= field->maximum && direction >= 0 && direction < 8) pressed |= ready_hat_buttons[direction];
            break;
        }
        case READY_FIELD_PADDLES: paddles = (uint8_t)value; paddles_in_use = true; break;
        case READY_FIELD_PADDLE_PROFILE: if (value) touched |= 1u << 31; break;
        case READY_FIELD_BATTERY:
            if (field->buttons) {                    /* Xbox: 0-3 charge, 4-5 no battery (USB), 7 connected */
                static const uint8_t percent[4] = { 10, 40, 70, 100 };
                raw->battery = percent[value & 3];
                raw->charging = (value & 0x0c) == 0;
            } else if (field->maximum > field->minimum) {
                raw->battery = (uint8_t)(trigger_value(value, field->minimum, field->maximum) * 100u / 65535u);
            }
            break;
        }
    }
    if (paddles_in_use) {                            /* a profile in the pad already maps its paddles */
        uint32_t all = READY_BUTTON_PADDLE1 | READY_BUTTON_PADDLE2 | READY_BUTTON_PADDLE3 | READY_BUTTON_PADDLE4;
        touched |= all;
        if (!(touched & 1u << 31)) pressed |= ((uint32_t)paddles & 15) * READY_BUTTON_PADDLE1;
    }
    touched &= ~(1u << 31);
    raw->buttons = (raw->buttons & ~touched) | pressed;
    return found;
}
