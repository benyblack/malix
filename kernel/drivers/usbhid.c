#include "usbhid.h"
#include "input.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "xhci.h"
#include <malix/input.h>

/* USB HID (see usbhid.h).  Descriptor formats: USB 2.0 spec chapter 9; HID
 * spec chapter 6 (reports) and appendix B (boot layouts).
 *
 * Every device is driven by its report descriptor, which a small parser
 * reduces to the fields this driver needs: for a keyboard the modifier bits
 * and the key array, for a pointer the X/Y/button/wheel fields (bit offset,
 * size, relative flag, logical range).
 *
 * No HID class request is sent unless there is no way around it: Apple's
 * virtual keyboard implements none and stops the whole VM on one.  The one
 * exception is a boot keyboard whose descriptor cannot be parsed -- it is
 * switched to the boot report layout (8 bytes: modifiers, reserved, six
 * usage slots) with SET_PROTOCOL.  A pointer whose descriptor cannot be
 * parsed falls back to the boot mouse layout (button byte, two signed 8-bit
 * relatives) if the interface is a boot mouse. */

#define USB_DESC_DEVICE    0x01U
#define USB_DESC_CONFIG    0x02U
#define USB_DESC_STRING    0x03U
#define USB_DESC_IFACE     0x04U
#define USB_DESC_ENDPOINT  0x05U
#define USB_DESC_HID       0x21U
#define USB_DESC_REPORT    0x22U

#define HID_PAGE_GD     0x01U /* generic desktop */
#define HID_PAGE_KEYS   0x07U /* keyboard/Keypad */
#define HID_PAGE_BUTTON 0x09U

#define USB_MAX_CONFIG_LEN 1024U
#define HID_MAX_KEYS        16U /* key slots tracked from one report */

/* --- USB descriptors (little-endian, packed) --- */

struct usb_dev_desc {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t bcdUSB;
    uint8_t  bDeviceClass;
    uint8_t  bDeviceSubClass;
    uint8_t  bDeviceProtocol;
    uint8_t  bMaxPacketSize0;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t  iManufacturer;
    uint8_t  iProduct;
    uint8_t  iSerialNumber;
    uint8_t  bNumConfigurations;
} __attribute__((packed));

struct usb_cfg_desc {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t wTotalLength;
    uint8_t  bNumInterfaces;
    uint8_t  bConfigurationValue;
    uint8_t  iConfiguration;
    uint8_t  bmAttributes;
    uint8_t  bMaxPower;
} __attribute__((packed));

struct usb_iface_desc {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint8_t bInterfaceNumber;
    uint8_t bAlternateSetting;
    uint8_t bNumEndpoints;
    uint8_t bInterfaceClass;
    uint8_t bInterfaceSubClass;
    uint8_t bInterfaceProtocol;
    uint8_t iInterface;
} __attribute__((packed));

struct usb_ep_desc {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint8_t  bEndpointAddress;
    uint8_t  bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t  bInterval;
} __attribute__((packed));

struct usb_hid_desc {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t bcdHID;
    uint8_t  bCountryCode;
    uint8_t  bNumDescriptors;
    uint8_t  bDescriptorType2;
    uint16_t wDescriptorLength;
} __attribute__((packed));

/* --- HID report descriptor parsing --- */

struct hid_field {
    int32_t  lmin;
    int32_t  lmax;
    uint16_t bit_pos;
    uint16_t size;
    bool     relative;
};

struct hid_pointer_desc {
    struct hid_field x;
    struct hid_field y;
    struct hid_field wheel;
    bool     has_x;
    bool     has_y;
    bool     has_wheel;
    uint16_t btn_bit[3];      /* 0xFFFF = absent */
    uint16_t btn_size;
    uint8_t  btn_report_id;
    uint8_t  report_id;       /* id of the movement report (0 = no ids) */
    bool     has_report_id;
    bool     ok;              /* X or Y found */
};

/* The parts of a keyboard report the driver reads: the eight modifier bits
 * (usages 0xE0..0xE7) and the array of key-usage slots */
struct hid_kbd_desc {
    uint16_t mod_bit[8];      /* 0xFFFF = absent */
    uint16_t key_bit;         /* first bit of the key array */
    uint16_t key_size;        /* bits per slot */
    uint8_t  key_count;       /* slots */
    uint8_t  report_id;       /* id of the key report (0 = no ids) */
    bool     has_report_id;
    bool     ok;              /* a key array was found */
};

enum hid_kind {
    HID_NONE = 0,
    HID_KEYBOARD,
    HID_POINTER,
    HID_BOOT_MOUSE,
};

struct hid_dev {
    enum hid_kind kind;
    uint8_t  slot;
    bool     absolute;
    /* keyboard: the report layout (ok = taken from the descriptor, else the
     * boot layout) and the previous report, so only changes are emitted */
    struct hid_kbd_desc kb;
    uint8_t  kmod;
    uint8_t  keys[HID_MAX_KEYS];
    uint8_t  nkeys;
    /* pointer */
    struct hid_pointer_desc ptr;
    uint8_t  prev_buttons;
};

static struct hid_dev hid_devs[XHCI_MAX_DEV_SLOTS];

/* Keyboard modifier bits: usages 0xE0..0xE7, the bit order of byte 0 in the
 * boot report */
static const uint16_t kbd_mod_codes[8] = {
    KEY_LEFTCTRL,  KEY_LEFTSHIFT, KEY_LEFTALT,  KEY_LEFTMETA,
    KEY_RIGHTCTRL, KEY_RIGHTSHIFT, KEY_RIGHTALT, KEY_RIGHTMETA,
};

static uint16_t hid_kbd_code(uint8_t u) {
    if (u >= 0x04U && u <= 0x1DU) {
        /* a..z: evdev numbers the letters in the AT keyboard's scancode
         * order, not alphabetically, so they need the table */
        static const uint16_t letters[26] = {
            KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I,
            KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R,
            KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
        };
        return letters[u - 0x04U];
    }
    if (u >= 0x1EU && u <= 0x27U) {
        return (uint16_t)(KEY_1 + (u - 0x1EU)); /* 1..9, 0 */
    }
    if (u >= 0x3AU && u <= 0x43U) {
        return (uint16_t)(KEY_F1 + (u - 0x3AU)); /* F1..F10 */
    }
    switch (u) {
    case 0x28: return KEY_ENTER;
    case 0x29: return KEY_ESC;
    case 0x2A: return KEY_BACKSPACE;
    case 0x2B: return KEY_TAB;
    case 0x2C: return KEY_SPACE;
    case 0x2D: return KEY_MINUS;
    case 0x2E: return KEY_EQUAL;
    case 0x2F: return KEY_LEFTBRACE;
    case 0x30: return KEY_RIGHTBRACE;
    case 0x31: return KEY_BACKSLASH;
    case 0x32: return KEY_102ND;
    case 0x33: return KEY_SEMICOLON;
    case 0x34: return KEY_APOSTROPHE;
    case 0x35: return KEY_GRAVE;
    case 0x36: return KEY_COMMA;
    case 0x37: return KEY_DOT;
    case 0x38: return KEY_SLASH;
    case 0x39: return KEY_CAPSLOCK;
    case 0x44: return KEY_F11;
    case 0x45: return KEY_F12;
    case 0x46: return KEY_SYSRQ;
    case 0x47: return KEY_SCROLLLOCK;
    case 0x48: return KEY_PAUSE;
    case 0x49: return KEY_INSERT;
    case 0x4A: return KEY_HOME;
    case 0x4B: return KEY_PAGEUP;
    case 0x4C: return KEY_DELETE;
    case 0x4D: return KEY_END;
    case 0x4E: return KEY_PAGEDOWN;
    case 0x4F: return KEY_RIGHT;
    case 0x50: return KEY_LEFT;
    case 0x51: return KEY_DOWN;
    case 0x52: return KEY_UP;
    case 0x53: return KEY_NUMLOCK;
    /* 0x54 = keypad '/': <malix/input.h> has no KEY_KPSLASH, unmapped */
    case 0x55: return KEY_KPASTERISK;
    case 0x56: return KEY_KPMINUS;
    case 0x57: return KEY_KPPLUS;
    case 0x58: return KEY_KPENTER;
    case 0x62: return KEY_KP0;
    case 0x63: return KEY_KPDOT;
    case 0x64: return KEY_102ND;  /* non-US backslash */
    case 0x65: return KEY_COMPOSE;
    case 0x66: return KEY_POWER;
    }
    if (u >= 0x59U && u <= 0x61U) {
        static const uint16_t kp[9] = {
            KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5,
            KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9,
        };
        return kp[u - 0x59U];
    }
    if (u >= 0xE0U && u <= 0xE7U) {
        return kbd_mod_codes[u - 0xE0U];
    }
    return 0;
}

/* Item-value sign extension per HID spec 6.2.2.2 (8/16/32-bit forms) */
static int32_t hid_item_value(const uint8_t *d, uint32_t size) {
    int32_t v = 0;
    for (uint32_t i = 0; i < size; i++) {
        v |= (int32_t)d[i] << (8U * i);
    }
    if (size == 1U && (v & 0x80)) {
        v |= (int32_t)0xFFFFFF00U;
    } else if (size == 2U && (v & 0x8000)) {
        v |= (int32_t)0xFFFF0000U;
    }
    return v;
}

/* Usages and usage pages are unsigned: a Usage Minimum of 0xE0 (LeftControl)
 * is the start of the eight modifier usages, not a negative number */
static uint32_t hid_item_unsigned(int32_t v, uint32_t size) {
    if (size == 1U) {
        return (uint32_t)(uint8_t)v;
    }
    if (size == 2U) {
        return (uint32_t)(uint16_t)v;
    }
    return (uint32_t)v;
}

static void hid_record_field(struct hid_pointer_desc *p, struct hid_kbd_desc *k,
                             uint16_t page, uint32_t usage, uint16_t bit,
                             uint16_t size, bool rel, int32_t lmin, int32_t lmax,
                             uint8_t report_id) {
    if (size == 0U || size > 32U) {
        return;
    }
    if (page == HID_PAGE_GD) {
        struct hid_field *f = NULL;
        if (usage == 0x30U && !p->has_x) {         /* X */
            f = &p->x;
            p->has_x = true;
        } else if (usage == 0x31U && !p->has_y) {  /* Y */
            f = &p->y;
            p->has_y = true;
        } else if (usage == 0x38U && !p->has_wheel) { /* Wheel */
            f = &p->wheel;
            p->has_wheel = true;
        }
        if (f != NULL) {
            f->bit_pos  = bit;
            f->size     = size;
            f->relative = rel;
            f->lmin     = lmin;
            f->lmax     = lmax;
            if (report_id != 0U) {
                p->has_report_id = true;
                p->report_id = report_id;
            }
        }
    } else if (page == HID_PAGE_BUTTON && usage >= 1U && usage <= 3U &&
               p->btn_bit[usage - 1U] == 0xFFFFU) {
        p->btn_bit[usage - 1U] = bit;
        p->btn_size = size;
        p->btn_report_id = report_id;
    } else if (page == HID_PAGE_KEYS && usage >= 0xE0U && usage <= 0xE7U &&
               k->mod_bit[usage - 0xE0U] == 0xFFFFU) {
        /* LeftControl..RightGUI, one bit each */
        k->mod_bit[usage - 0xE0U] = bit;
        if (report_id != 0U) {
            k->has_report_id = true;
            k->report_id = report_id;
        }
    }
}

/* An array of key usages, one per slot.  Adjacent arrays with the same slot
 * size are one longer array. */
static void hid_record_keys(struct hid_kbd_desc *k, uint16_t bit, uint16_t size,
                            uint16_t count, uint8_t report_id) {
    if (size == 0U || size > 8U || count == 0U || count > HID_MAX_KEYS) {
        return;
    }
    if (k->ok) {
        if (k->key_size == size && k->key_count + count <= HID_MAX_KEYS &&
            (uint32_t)k->key_bit + (uint32_t)k->key_count * size == bit) {
            k->key_count = (uint8_t)(k->key_count + count);
        }
        return;
    }
    k->key_bit   = bit;
    k->key_size  = size;
    k->key_count = (uint8_t)count;
    k->ok        = true;
    if (report_id != 0U) {
        k->has_report_id = true;
        k->report_id = report_id;
    }
}

/* Minimal HID report-descriptor parser (spec 6.2.2): tracks the global item
 * state (with push/pop), the local usage state and a running input bit
 * offset; records the fields a pointer or a keyboard needs.  Output/feature
 * reports and collections are skipped (they do not advance the input bit
 * offset). */
static void hid_parse_report(const uint8_t *d, uint32_t len,
                             struct hid_pointer_desc *p,
                             struct hid_kbd_desc *k) {
    struct hid_global {
        uint16_t usage_page;
        int32_t  lmin;
        int32_t  lmax;
        uint16_t size;
        uint16_t count;
        uint8_t  report_id;
    } g = { 0, 0, 0, 0, 0, 0 };
    struct hid_global stack[8];
    uint32_t sp = 0;
    uint32_t in_bit = 0;
    uint32_t l_usages[16];  /* local Usage items, consumed in order */
    uint32_t l_n = 0;
    uint32_t l_umin = 0;
    uint32_t l_umax = 0;
    bool l_range = false;   /* usages came as Usage Minimum/Maximum */
    uint32_t pos = 0;

    memset(p, 0, sizeof(*p));
    p->btn_bit[0] = 0xFFFFU;
    p->btn_bit[1] = 0xFFFFU;
    p->btn_bit[2] = 0xFFFFU;
    memset(k, 0, sizeof(*k));
    for (uint8_t m = 0; m < 8U; m++) {
        k->mod_bit[m] = 0xFFFFU;
    }

    while (pos < len) {
        uint8_t prefix = d[pos++];
        if (prefix == 0xFEU) {
            /* long item: size byte, tag byte, then data */
            if (pos >= len) {
                break;
            }
            pos += 2U + d[pos];
            continue;
        }
        uint32_t size = prefix & 3U;
        if (size == 3U) {
            size = 4U;
        }
        uint8_t type = (uint8_t)((prefix >> 2) & 3U);
        uint8_t tag = (uint8_t)(prefix >> 4);
        if (pos + size > len) {
            break;
        }
        int32_t v = hid_item_value(d + pos, size);
        pos += size;

        if (type == 1U) { /* global */
            switch (tag) {
            case 0x0: g.usage_page = (uint16_t)hid_item_unsigned(v, size); break; /* Usage Page */
            case 0x1: g.lmin = v; break;                 /* Logical Min */
            case 0x2: g.lmax = v; break;                 /* Logical Max */
            case 0x7: g.size = (uint16_t)v; break;       /* Report Size */
            case 0x8: g.report_id = (uint8_t)v; break;   /* Report ID */
            case 0x9: g.count = (uint16_t)v; break;      /* Report Count */
            case 0xA: if (sp < 8U) { stack[sp++] = g; } break; /* Push */
            case 0xB: if (sp > 0U) { g = stack[--sp]; } break; /* Pop */
            default: break;
            }
        } else if (type == 2U) { /* local */
            switch (tag) {
            case 0x0:                       /* Usage */
                if (l_n < 16U) {
                    l_usages[l_n++] = hid_item_unsigned(v, size);
                }
                l_range = false;
                break;
            case 0x1: l_umin = hid_item_unsigned(v, size); l_range = true; break; /* Min */
            case 0x2: l_umax = hid_item_unsigned(v, size); l_range = true; break; /* Max */
            default: break;
            }
        } else if (type == 0U && tag == 0x8U) { /* main INPUT */
            bool is_const = (v & 1) != 0;
            bool is_var   = (v & 2) != 0;
            bool is_rel   = (v & 4) != 0;
            if (!is_const && is_var && g.count > 0U && g.count <= 64U) {
                for (uint32_t i = 0; i < g.count; i++) {
                    uint32_t usage = 0;
                    if (l_range) {
                        usage = (l_umax >= l_umin) ? (l_umin + i) : l_umin;
                    } else if (l_n > 0U) {
                        usage = (i < l_n) ? l_usages[i] : l_usages[l_n - 1U];
                    }
                    hid_record_field(p, k, g.usage_page, usage,
                                     (uint16_t)in_bit, g.size, is_rel,
                                     g.lmin, g.lmax, g.report_id);
                    in_bit += g.size;
                }
            } else {
                if (!is_const && !is_var && g.usage_page == HID_PAGE_KEYS) {
                    hid_record_keys(k, (uint16_t)in_bit, g.size, g.count,
                                    g.report_id);
                }
                /* constant/array fields still occupy their bits */
                in_bit += (uint32_t)g.size * g.count;
            }
            l_n = 0;
            l_range = false;
        }
    }

    /* Buttons must live in the same report as the movement */
    if (p->has_report_id && p->btn_report_id != p->report_id) {
        p->btn_bit[0] = 0xFFFFU;
        p->btn_bit[1] = 0xFFFFU;
        p->btn_bit[2] = 0xFFFFU;
    }
    p->ok = p->has_x || p->has_y;
}

static uint32_t hid_get_bits(const uint8_t *r, uint32_t len, uint16_t bit,
                             uint16_t nbits) {
    uint32_t v = 0;
    for (uint16_t i = 0; i < nbits; i++) {
        uint32_t b = (uint32_t)bit + i;
        uint32_t byte = b >> 3;
        if (byte >= len) {
            break;
        }
        if ((r[byte] >> (b & 7U)) & 1U) {
            v |= 1U << i;
        }
    }
    return v;
}

/* Sign-extended field value (values are signed when logical min < 0) */
static int32_t hid_field_value(const struct hid_field *f, const uint8_t *r,
                               uint32_t len) {
    uint32_t v = hid_get_bits(r, len, f->bit_pos, f->size);
    int32_t sv = (int32_t)v;
    if (f->lmin < 0 && f->size > 0U && f->size < 32U) {
        uint32_t sign = 1U << (f->size - 1U);
        if ((v & sign) != 0U) {
            sv = (int32_t)(v | ~((sign << 1) - 1U));
        }
    }
    return sv;
}

/* Absolute axes are normalised to 0..ABS_MAX like virtio-tablet (spec of the
 * input core) */
static int32_t hid_scale_abs(const struct hid_field *f, const uint8_t *r,
                             uint32_t len) {
    int32_t v = hid_field_value(f, r, len);
    int32_t lmin = f->lmin;
    int32_t lmax = f->lmax;
    if (lmax <= lmin) {
        return 0;
    }
    if (v < lmin) {
        v = lmin;
    }
    if (v > lmax) {
        v = lmax;
    }
    return (int32_t)(((int64_t)(v - lmin) * (int64_t)ABS_MAX) /
                     (int64_t)(lmax - lmin));
}

static struct hid_dev *hid_dev_by_slot(uint8_t slot) {
    for (uint32_t i = 0; i < XHCI_MAX_DEV_SLOTS; i++) {
        if (hid_devs[i].kind != HID_NONE && hid_devs[i].slot == slot) {
            return &hid_devs[i];
        }
    }
    return NULL;
}

/* --- Report decoding (runs outside every lock, and one report at a time:
 * the poll of the controller hands them on in their order, see xhci_poll) --- */

/* Emits what changed between the previous report and this one: `mod` holds
 * the eight modifier bits in boot-report order, `keys` the HID key usages
 * with 0 for an empty slot */
static void hid_emit_keys(struct hid_dev *st, uint8_t mod, const uint8_t *keys,
                          uint8_t nkeys) {
    for (uint8_t i = 0; i < nkeys; i++) {
        if (keys[i] >= 1U && keys[i] <= 3U) {
            return; /* ErrorRollOver etc.: drop the report */
        }
    }

    bool any = false;

    for (uint8_t b = 0; b < 8U; b++) {
        uint8_t mask = (uint8_t)(1U << b);
        if (((mod ^ st->kmod) & mask) != 0U) {
            input_push(EV_KEY, kbd_mod_codes[b], (mod & mask) ? 1 : 0);
            any = true;
        }
    }

    /* Released usage slots */
    for (uint8_t i = 0; i < st->nkeys; i++) {
        uint8_t old = st->keys[i];
        if (old == 0U) {
            continue;
        }
        bool still = false;
        for (uint8_t j = 0; j < nkeys; j++) {
            if (keys[j] == old) {
                still = true;
                break;
            }
        }
        if (!still) {
            uint16_t code = hid_kbd_code(old);
            if (code != 0U) {
                input_push(EV_KEY, code, 0);
                any = true;
            }
        }
    }
    /* Newly pressed usage slots */
    for (uint8_t j = 0; j < nkeys; j++) {
        uint8_t u = keys[j];
        if (u == 0U) {
            continue;
        }
        bool was = false;
        for (uint8_t i = 0; i < st->nkeys; i++) {
            if (st->keys[i] == u) {
                was = true;
                break;
            }
        }
        if (!was) {
            uint16_t code = hid_kbd_code(u);
            if (code != 0U) {
                input_push(EV_KEY, code, 1);
                any = true;
            }
        }
    }

    /* Unchanged reports stay silent so readers see press then release */
    if (any) {
        input_sync();
        memset(st->keys, 0, sizeof(st->keys));
        memcpy(st->keys, keys, nkeys);
        st->nkeys = nkeys;
        st->kmod = mod;
    }
}

/* Boot layout: modifier byte, reserved byte, then six usage slots */
static void hid_decode_boot_keyboard(struct hid_dev *st, const uint8_t *r,
                                     uint32_t len) {
    if (len < 2U) {
        return;
    }
    uint8_t nkeys = (len >= 8U) ? 6U : (uint8_t)(len - 2U);
    hid_emit_keys(st, r[0], r + 2, nkeys);
}

/* The layout taken from the report descriptor */
static void hid_decode_keyboard(struct hid_dev *st, const uint8_t *r,
                                uint32_t len) {
    const struct hid_kbd_desc *k = &st->kb;
    if (k->has_report_id) {
        if (len == 0U || r[0] != k->report_id) {
            return; /* a different report type (e.g. consumer controls) */
        }
        r++;
        len--;
    }

    uint8_t mod = 0;
    for (uint8_t m = 0; m < 8U; m++) {
        if (k->mod_bit[m] != 0xFFFFU &&
            (hid_get_bits(r, len, k->mod_bit[m], 1U) & 1U) != 0U) {
            mod |= (uint8_t)(1U << m);
        }
    }

    uint8_t keys[HID_MAX_KEYS];
    for (uint8_t i = 0; i < k->key_count; i++) {
        keys[i] = (uint8_t)hid_get_bits(r, len,
                                       (uint16_t)(k->key_bit +
                                                  (uint16_t)i * k->key_size),
                                       k->key_size);
    }
    hid_emit_keys(st, mod, keys, k->key_count);
}

static bool hid_push_buttons(struct hid_dev *st, uint8_t cur) {
    uint8_t diff = (uint8_t)(cur ^ st->prev_buttons);
    static const uint16_t btn[3] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
    bool any = false;
    for (uint8_t b = 0; b < 3U; b++) {
        if (diff & (1U << b)) {
            input_push(EV_KEY, btn[b], (cur & (1U << b)) ? 1 : 0);
            any = true;
        }
    }
    st->prev_buttons = cur;
    return any;
}

static void hid_decode_pointer(struct hid_dev *st, const uint8_t *r,
                               uint32_t len) {
    const struct hid_pointer_desc *p = &st->ptr;
    if (p->has_report_id) {
        if (len == 0U || r[0] != p->report_id) {
            return; /* a different report type (e.g. consumer controls) */
        }
        r++;
        len--;
    }

    bool any = false;
    if (p->has_x) {
        if (p->x.relative) {
            int32_t v = hid_field_value(&p->x, r, len);
            if (v != 0) {
                input_push(EV_REL, REL_X, v);
                any = true;
            }
        } else {
            input_push(EV_ABS, ABS_X, hid_scale_abs(&p->x, r, len));
            any = true;
        }
    }
    if (p->has_y) {
        if (p->y.relative) {
            int32_t v = hid_field_value(&p->y, r, len);
            if (v != 0) {
                input_push(EV_REL, REL_Y, v);
                any = true;
            }
        } else {
            input_push(EV_ABS, ABS_Y, hid_scale_abs(&p->y, r, len));
            any = true;
        }
    }
    if (p->has_wheel) {
        int32_t v = hid_field_value(&p->wheel, r, len);
        if (v != 0) {
            input_push(EV_REL, REL_WHEEL, v);
            any = true;
        }
    }

    uint8_t cur = 0;
    for (uint8_t b = 0; b < 3U; b++) {
        if (p->btn_bit[b] != 0xFFFFU &&
            (hid_get_bits(r, len, p->btn_bit[b], p->btn_size) & 1U)) {
            cur |= (uint8_t)(1U << b);
        }
    }
    if (hid_push_buttons(st, cur)) {
        any = true;
    }
    if (any) {
        input_sync();
    }
}

/* Boot-protocol mouse fallback: button byte, two signed 8-bit relatives */
static void hid_decode_boot_mouse(struct hid_dev *st, const uint8_t *r,
                                  uint32_t len) {
    if (len < 3U) {
        return;
    }
    uint8_t cur = (uint8_t)(r[0] & 7U);
    int32_t x = (int8_t)r[1];
    int32_t y = (int8_t)r[2];
    bool any = false;
    if (x != 0) {
        input_push(EV_REL, REL_X, x);
        any = true;
    }
    if (y != 0) {
        input_push(EV_REL, REL_Y, y);
        any = true;
    }
    if (hid_push_buttons(st, cur)) {
        any = true;
    }
    if (any) {
        input_sync();
    }
}

static void usbhid_on_report(uint8_t slot, const uint8_t *buf, uint32_t len) {
    struct hid_dev *st = hid_dev_by_slot(slot);
    if (st == NULL) {
        return;
    }
    switch (st->kind) {
    case HID_KEYBOARD:
        if (st->kb.ok) {
            hid_decode_keyboard(st, buf, len);
        } else {
            hid_decode_boot_keyboard(st, buf, len);
        }
        break;
    case HID_POINTER:
        hid_decode_pointer(st, buf, len);
        break;
    case HID_BOOT_MOUSE:
        hid_decode_boot_mouse(st, buf, len);
        break;
    default:
        break;
    }
}

/* --- Enumeration helpers --- */

static int usb_control(uint8_t slot, uint8_t rt, uint8_t req, uint16_t value,
                       uint16_t index, void *data, uint16_t len,
                       uint16_t *got, bool data_in) {
    struct usb_setup s;
    s.bmRequestType = rt;
    s.bRequest = req;
    s.wValue = value;
    s.wIndex = index;
    s.wLength = len;
    return xhci_control_transfer(slot, &s, data, len, got, data_in);
}

static void usb_log_hex(const char *prefix, const uint8_t *b, uint32_t n) {
    kprintf("%s", prefix);
    for (uint32_t i = 0; i < n; i++) {
        kprintf(" %02x", b[i]);
    }
    kprintf("\n");
}

void usbhid_init(void) {
    memset(hid_devs, 0, sizeof(hid_devs));
    xhci_set_report_handler(usbhid_on_report);

    uint32_t n = xhci_dev_count();
    uint32_t active = 0;
    for (uint32_t i = 0; i < n; i++) {
        struct xhci_usb_dev *ud = xhci_dev(i);
        if (ud == NULL) {
            continue;
        }
        uint8_t slot = ud->slot_id;
        uint8_t *dma = (uint8_t *)palloc_zero(); /* descriptor bounce page */
        if (dma == NULL) {
            continue;
        }

        /* GET_DESCRIPTOR device */
        uint16_t got = 0;
        if (usb_control(slot, 0x80U, 0x06U, 0x0100U, 0U, dma,
                        sizeof(struct usb_dev_desc), &got, true) < 0 ||
            got < 8U) {
            kprintf("[usb] slot %u: get device descriptor failed\n", slot);
            pfree(dma);
            continue;
        }
        struct usb_dev_desc dd;
        memset(&dd, 0, sizeof(dd));
        memcpy(&dd, dma, (size_t)got < sizeof(dd) ? (size_t)got : sizeof(dd));
        ud->vendor = dd.idVendor;
        ud->product = dd.idProduct;

        /* The descriptor corrects the speed-based EP0 guess (super-speed
         * encodes 512 as bMaxPacketSize0 == 9) */
        if (dd.bMaxPacketSize0 != 0U) {
            uint16_t mps = dd.bMaxPacketSize0;
            if (mps == 9U) {
                mps = 512U;
            }
            if (mps != ud->mps0 && xhci_evaluate_ep0(slot, mps) < 0) {
                kprintf("[usb] slot %u: evaluate ep0 mps %u failed\n", slot, mps);
            }
        }

        /* GET_DESCRIPTOR config: 9-byte header, then the whole thing */
        struct usb_cfg_desc cd;
        if (usb_control(slot, 0x80U, 0x06U, 0x0200U, 0U, dma,
                        sizeof(cd), &got, true) < 0 ||
            got < 9U) {
            kprintf("[usb] slot %u: get config descriptor failed\n", slot);
            pfree(dma);
            continue;
        }
        memcpy(&cd, dma, sizeof(cd));
        uint16_t total = cd.wTotalLength;
        if (total < 9U || total > USB_MAX_CONFIG_LEN) {
            total = USB_MAX_CONFIG_LEN;
        }
        if (usb_control(slot, 0x80U, 0x06U, 0x0200U, 0U, dma, total, &got,
                        true) < 0) {
            kprintf("[usb] slot %u: get config descriptor failed\n", slot);
            pfree(dma);
            continue;
        }

        /* Walk the configuration: first HID interface, its interrupt-IN
         * endpoint and its report-descriptor length */
        bool have_iface = false;
        struct usb_iface_desc iface;
        uint16_t ep_mps = 0;
        uint8_t ep_num = 0;
        uint8_t ep_interval = 0;
        uint16_t report_len = 0;
        uint32_t pos = 0;
        uint8_t cur_class = 0;
        uint8_t cur_sub = 0;
        uint8_t cur_proto = 0;
        uint8_t cur_iface = 0;
        bool cur_hid = false;
        while (pos + 2U <= got) {
            uint8_t blen = dma[pos];
            uint8_t btype = dma[pos + 1U];
            if (blen < 2U || pos + blen > got) {
                break;
            }
            if (btype == USB_DESC_IFACE && blen >= 9U) {
                struct usb_iface_desc id;
                memcpy(&id, dma + pos, sizeof(id));
                cur_class = id.bInterfaceClass;
                cur_sub = id.bInterfaceSubClass;
                cur_proto = id.bInterfaceProtocol;
                cur_iface = id.bInterfaceNumber;
                cur_hid = false;
            } else if (btype == USB_DESC_HID && blen >= 9U && cur_class == 3U) {
                struct usb_hid_desc hd;
                memcpy(&hd, dma + pos, sizeof(hd));
                cur_hid = true;
                if (hd.bDescriptorType2 == USB_DESC_REPORT) {
                    report_len = hd.wDescriptorLength;
                }
            } else if (btype == USB_DESC_ENDPOINT && blen >= 7U &&
                       cur_class == 3U && cur_hid && !have_iface) {
                struct usb_ep_desc ed;
                memcpy(&ed, dma + pos, sizeof(ed));
                if ((ed.bEndpointAddress & 0x80U) != 0U &&
                    (ed.bmAttributes & 3U) == 3U) {
                    have_iface = true;
                    iface.bInterfaceNumber = cur_iface;
                    iface.bInterfaceSubClass = cur_sub;
                    iface.bInterfaceProtocol = cur_proto;
                    ep_num = (uint8_t)(ed.bEndpointAddress & 0x0FU);
                    ep_mps = ed.wMaxPacketSize;
                    ep_interval = ed.bInterval;
                }
            }
            pos += blen;
        }

        if (!have_iface) {
            kprintf("[usb] slot %u: %04x:%04x -> no HID interface (ignored)\n",
                    slot, ud->vendor, ud->product);
            pfree(dma);
            continue;
        }

        struct hid_dev *st = NULL;
        for (uint32_t k = 0; k < XHCI_MAX_DEV_SLOTS; k++) {
            if (hid_devs[k].kind == HID_NONE) {
                st = &hid_devs[k];
                break;
            }
        }
        if (st == NULL) {
            pfree(dma);
            continue;
        }
        memset(st, 0, sizeof(*st));
        st->slot = slot;

        /* The device is configured before its first class request: in the
         * address state a device stalls those.  SET_CONFIGURATION also
         * returns every interface to its default alternate setting, so no
         * SET_INTERFACE follows it: Apple's virtual devices do not implement
         * that request. */
        if (usb_control(slot, 0x00U, 0x09U, cd.bConfigurationValue, 0U,
                        NULL, 0U, NULL, false) < 0) {
            kprintf("[usb] slot %u: set configuration failed\n", slot);
            st->kind = HID_NONE;
            pfree(dma);
            continue;
        }

        /* Report descriptor (HID class spec 7.1.1): it tells a keyboard where
         * its modifier bits and key array are, and a pointer its axes. */
        if (report_len == 0U) {
            report_len = 64U;
        }
        if (report_len > USB_MAX_CONFIG_LEN) {
            report_len = USB_MAX_CONFIG_LEN;
        }
        uint16_t rgot = 0;
        if (usb_control(slot, 0x81U, 0x06U, (uint16_t)(USB_DESC_REPORT << 8),
                        iface.bInterfaceNumber, dma, report_len, &rgot,
                        true) < 0 || rgot == 0U) {
            kprintf("[usb] slot %u: get report descriptor failed\n", slot);
            rgot = 0U;
        }
        struct hid_pointer_desc pd;
        struct hid_kbd_desc kd;
        hid_parse_report(dma, rgot, &pd, &kd);

        if (iface.bInterfaceProtocol == 1U) {
            /* Keyboard */
            st->kind = HID_KEYBOARD;
            if (kd.ok) {
                st->kb = kd;
                kprintf("[usb] slot %u: %04x:%04x -> HID keyboard (report protocol)\n",
                        slot, ud->vendor, ud->product);
            } else if (iface.bInterfaceSubClass == 1U) {
                /* A boot interface whose descriptor is not understood: fall
                 * back to the boot report layout */
                kprintf("[usb] slot %u: report desc %u bytes:", slot, rgot);
                usb_log_hex("", dma, rgot > 48U ? 48U : rgot);
                if (usb_control(slot, 0x21U, 0x0BU, 0U, iface.bInterfaceNumber,
                                NULL, 0U, NULL, false) < 0) {
                    kprintf("[usb] slot %u: set protocol boot failed\n", slot);
                }
                kprintf("[usb] slot %u: %04x:%04x -> HID keyboard (boot protocol)\n",
                        slot, ud->vendor, ud->product);
            } else {
                kprintf("[usb] slot %u: %04x:%04x -> HID keyboard with unusable report descriptor (ignored)\n",
                        slot, ud->vendor, ud->product);
                st->kind = HID_NONE;
                pfree(dma);
                continue;
            }
        } else {
            /* Pointer */
            kprintf("[usb] slot %u: report desc %u bytes:", slot, rgot);
            usb_log_hex("", dma, rgot > 48U ? 48U : rgot);

            if (pd.ok) {
                st->kind = HID_POINTER;
                st->absolute = pd.has_x ? !pd.x.relative : !pd.y.relative;
                st->ptr = pd;
                if (st->absolute) {
                    kprintf("[usb] slot %u: %04x:%04x -> HID pointer (absolute, X %d..%d%s)\n",
                            slot, ud->vendor, ud->product, pd.x.lmin, pd.x.lmax,
                            pd.has_wheel ? ", wheel" : "");
                } else {
                    kprintf("[usb] slot %u: %04x:%04x -> HID pointer (relative%s)\n",
                            slot, ud->vendor, ud->product,
                            pd.has_wheel ? ", wheel" : "");
                }
            } else if (iface.bInterfaceSubClass == 1U &&
                       iface.bInterfaceProtocol == 2U) {
                st->kind = HID_BOOT_MOUSE;
                kprintf("[usb] slot %u: %04x:%04x -> HID pointer (boot mouse)\n",
                        slot, ud->vendor, ud->product);
            } else {
                kprintf("[usb] slot %u: %04x:%04x -> HID device with unusable report descriptor (ignored)\n",
                        slot, ud->vendor, ud->product);
                st->kind = HID_NONE;
                pfree(dma);
                continue;
            }
        }

        if (xhci_start_int_ep(slot, ep_num, ep_mps, ep_interval) < 0) {
            kprintf("[usb] slot %u: interrupt endpoint did not start\n", slot);
            st->kind = HID_NONE;
            pfree(dma);
            continue;
        }
        active++;
        pfree(dma);
    }

    if (active > 0) {
        input_register("usb-hid");
        input_set_drain(xhci_poll);
        kprintf("[usb] HID: %u device(s) feeding /dev/input (poll-driven)\n",
                active);
    }
}
