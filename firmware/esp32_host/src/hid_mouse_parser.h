// hid_mouse_parser.h â€” find the mouse fields in any HID report descriptor.
//
// Plain C++ with no Arduino/ESP-IDF dependencies, so it can be unit-tested on a
// PC (see test/test_hid_mouse_parser.cpp).
//
// parseHidMouse() walks a report descriptor, looks for a Generic Desktop / Mouse
// application collection, and records where each field sits in the input report
// (bit offset + size). That covers the layouts real mice use: report IDs or not,
// 8/12/16-bit X/Y, buttons anywhere, wheel as GD Wheel, tilt as Consumer AC Pan.
// extractMouse() then pulls those fields out of one report.
//
// bootMouseLayout() is the fallback for a boot-protocol mouse whose descriptor
// could not be used: after SET_PROTOCOL(boot) every such mouse sends
// [buttons][x i8][y i8]([wheel i8]).

#pragma once
#include <stdint.h>
#include <string.h>

static const int HID_MOUSE_MAX_BUTTONS = 16;
static const uint16_t HID_NO_FIELD = 0xFFFF;

struct HidField {
  uint16_t bitOff = HID_NO_FIELD;  // offset in the report, after any report ID byte
  uint8_t  bits = 0;
  bool     isSigned = false;
  bool present() const { return bitOff != HID_NO_FIELD; }
};

struct HidMouseLayout {
  bool     valid = false;
  bool     usesReportIds = false;  // every report on this interface starts with an ID byte
  uint8_t  reportId = 0;           // the ID of the mouse report (when usesReportIds)
  uint16_t btnOff[HID_MOUSE_MAX_BUTTONS];  // bit offset of button n+1, HID_NO_FIELD if absent
  uint8_t  buttonCount = 0;        // highest button number present
  HidField x, y, wheel, hwheel;
  uint16_t reportBits = 0;         // size of the mouse report payload in bits

  HidMouseLayout() { for (int i = 0; i < HID_MOUSE_MAX_BUTTONS; i++) btnOff[i] = HID_NO_FIELD; }
};

struct HidMouseSample {
  uint16_t buttons;  // bit n = button n+1 (bit0 left, 1 right, 2 middle, 3 back, 4 forward)
  int16_t  dx, dy;
  int8_t   wheel, hwheel;
};

// ---------------------------------------------------------------------------

static inline uint32_t hidItemData(const uint8_t *p, int size) {
  uint32_t v = 0;
  for (int i = 0; i < size; i++) v |= (uint32_t)p[i] << (8 * i);
  return v;
}

static inline int32_t hidItemSigned(const uint8_t *p, int size) {
  uint32_t v = hidItemData(p, size);
  if (size == 1) return (int8_t)v;
  if (size == 2) return (int16_t)v;
  return (int32_t)v;
}

// Returns true and fills *out when the descriptor contains a usable relative
// mouse (X and Y at least). *out is left invalid otherwise.
static inline bool parseHidMouse(const uint8_t *d, int len, HidMouseLayout *out) {
  *out = HidMouseLayout();
  if (!d || len <= 0) return false;

  struct Globals {
    uint16_t usagePage;
    int32_t  logicalMin;
    uint32_t reportSize, reportCount;
    uint8_t  reportId;
  };
  Globals g = {};
  Globals stack[4];
  int sp = 0;

  // Local state, cleared after every main item.
  static const int MAX_USAGES = 16;
  // A short usage takes the Usage Page in effect at the MAIN item (HID 1.11
  // §6.2.2.8), so usages are stored raw and resolved there by full().
  uint32_t usages[MAX_USAGES];
  bool usageExt[MAX_USAGES];    // given as a 4-byte extended usage (page in the high 16 bits)
  int nUsages = 0;
  uint32_t usageMin = 0, usageMax = 0;
  bool minExt = false, maxExt = false, haveRange = false;
  auto full = [&](uint32_t raw, bool ext) { return ext ? raw : ((uint32_t)g.usagePage << 16) | (raw & 0xFFFF); };

  // Running input-report size per report ID. 32-bit and saturating: Report Size
  // and Count come from the device, and their product can be anything.
  uint32_t inputBits[256];
  memset(inputBits, 0, sizeof(inputBits));
  static const uint32_t MAX_REPORT_BITS = 0xFFF0;  // anything past this can't be a real field

  // Collection tracking: depth, and the depth of the mouse application collection (-1 = not in one).
  int depth = 0, mouseDepth = -1;
  bool mouseDone = false;       // only the first mouse collection is used
  bool haveMouseId = false;
  uint8_t mouseId = 0;
  HidMouseLayout L;

  for (int i = 0; i < len;) {
    const uint8_t prefix = d[i];
    if (prefix == 0xFE) {       // long item: skip it
      if (i + 1 >= len) break;
      i += 3 + d[i + 1];
      continue;
    }
    int size = prefix & 0x03;
    if (size == 3) size = 4;
    if (i + 1 + size > len) break;
    const uint8_t *data = &d[i + 1];
    const uint32_t u = hidItemData(data, size);
    const uint8_t type = (prefix >> 2) & 0x03;   // 0 main, 1 global, 2 local
    const uint8_t tag  = prefix >> 4;
    i += 1 + size;

    if (type == 1) {            // ---- global
      switch (tag) {
        case 0x0: g.usagePage = (uint16_t)u; break;
        case 0x1: g.logicalMin = hidItemSigned(data, size); break;
        case 0x7: g.reportSize = u; break;
        case 0x8: g.reportId = (uint8_t)u; L.usesReportIds = true; break;
        case 0x9: g.reportCount = u; break;
        case 0xA: if (sp < 4) stack[sp++] = g; break;   // push
        case 0xB: if (sp > 0) g = stack[--sp]; break;   // pop
        default: break;         // logical max, physical, unit, exponent: not needed
      }
      continue;
    }

    if (type == 2) {            // ---- local
      const bool ext = size == 4;
      switch (tag) {
        case 0x0: if (nUsages < MAX_USAGES) { usageExt[nUsages] = ext; usages[nUsages++] = u; } break;
        case 0x1: usageMin = u; minExt = ext; haveRange = true; break;
        case 0x2: usageMax = u; maxExt = ext; haveRange = true; break;
        default: break;
      }
      continue;
    }

    if (type != 0) continue;    // reserved item type

    // ---- main
    if (tag == 0xA) {           // collection
      depth++;
      const bool application = size > 0 && u == 0x01;
      if (application && mouseDepth < 0 && !mouseDone && nUsages > 0 && full(usages[0], usageExt[0]) == 0x00010002)
        mouseDepth = depth;
    } else if (tag == 0xC) {    // end collection
      if (depth == mouseDepth) { mouseDepth = -1; mouseDone = true; }
      if (depth > 0) depth--;
    } else if (tag == 0x8) {    // input
      const bool constant = u & 0x01;
      const bool variable = u & 0x02;
      const bool relative = u & 0x04;
      uint32_t &off = inputBits[g.reportId];
      const uint32_t start = off;
      const uint64_t total = (uint64_t)g.reportCount * g.reportSize;
      off = (uint32_t)(start + total > MAX_REPORT_BITS ? MAX_REPORT_BITS : start + total);

      const bool inMouse = mouseDepth >= 0 && (!haveMouseId || mouseId == g.reportId);
      const bool wanted = inMouse && !constant && variable && g.reportSize >= 1 && g.reportSize <= 32;
      // Only mouse fields are looked at one by one, and at most 64 of them per
      // item, so a hostile Report Count can't stall the USB task.
      const uint32_t nFields = wanted ? (g.reportCount < 64 ? g.reportCount : 64) : 0;

      for (uint32_t n = 0; n < nFields; n++) {
        const uint32_t fieldOff = start + n * g.reportSize;
        if (fieldOff + g.reportSize > MAX_REPORT_BITS) break;

        uint32_t usage;
        if (nUsages > 0) {
          const int k = n < (uint32_t)nUsages ? (int)n : nUsages - 1;
          usage = full(usages[k], usageExt[k]);
        } else if (haveRange) {
          usage = full(usageMin, minExt) + n;
          if (usage > full(usageMax, maxExt)) continue;
        } else {
          continue;
        }

        const uint16_t page = usage >> 16, id = usage & 0xFFFF;
        HidField f;
        f.bitOff = (uint16_t)fieldOff;
        f.bits = (uint8_t)g.reportSize;
        f.isSigned = g.logicalMin < 0;

        bool used = true;
        if (page == 0x09 && id >= 1 && id <= HID_MOUSE_MAX_BUTTONS && g.reportSize == 1) {
          L.btnOff[id - 1] = (uint16_t)fieldOff;
          if (id > L.buttonCount) L.buttonCount = (uint8_t)id;
        } else if (page == 0x01 && id == 0x30 && relative) {
          L.x = f;
        } else if (page == 0x01 && id == 0x31 && relative) {
          L.y = f;
        } else if (page == 0x01 && id == 0x38) {
          L.wheel = f;
        } else if (page == 0x0C && id == 0x0238) {
          L.hwheel = f;
        } else {
          used = false;
        }
        if (used && !haveMouseId) { haveMouseId = true; mouseId = g.reportId; }
      }
    }

    // Every main item clears the local state.
    nUsages = 0;
    haveRange = false;
    usageMin = usageMax = 0;
  }

  if (!L.x.present() || !L.y.present()) return false;
  L.reportId = mouseId;
  L.reportBits = (uint16_t)inputBits[mouseId];
  L.valid = true;
  *out = L;
  return true;
}

// Layout of a mouse in boot protocol: [buttons][x i8][y i8]([wheel i8]).
static inline HidMouseLayout bootMouseLayout() {
  HidMouseLayout L;
  for (int b = 0; b < 8; b++) L.btnOff[b] = (uint16_t)b;
  L.buttonCount = 8;
  L.x.bitOff = 8;      L.x.bits = 8;      L.x.isSigned = true;
  L.y.bitOff = 16;     L.y.bits = 8;      L.y.isSigned = true;
  L.wheel.bitOff = 24; L.wheel.bits = 8;  L.wheel.isSigned = true;  // optional (4-byte reports)
  L.reportBits = 24;
  L.valid = true;
  return L;
}

// Read `bits` bits (LSB first) at bit offset `off`. Returns false if they run
// past the end of the buffer.
static inline bool hidReadBits(const uint8_t *buf, int len, uint16_t off, uint8_t bits,
                               bool isSigned, int32_t *out) {
  if (bits == 0 || bits > 32 || (int)off + bits > len * 8) return false;
  uint32_t v = 0;
  for (uint8_t b = 0; b < bits; b++) {
    const uint16_t pos = off + b;
    if (buf[pos >> 3] & (1u << (pos & 7))) v |= 1u << b;
  }
  if (isSigned && bits < 32 && (v & (1u << (bits - 1)))) v |= ~0u << bits;
  *out = (int32_t)v;
  return true;
}

static inline int32_t hidClamp(int32_t v, int32_t lo, int32_t hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

// Decode one input report. Returns false when it is not the mouse report (a
// different report ID) or too short to hold X and Y.
static inline bool extractMouse(const HidMouseLayout &L, const uint8_t *rpt, int len, HidMouseSample *s) {
  if (!L.valid || len <= 0) return false;
  if (L.usesReportIds) {
    if (rpt[0] != L.reportId) return false;
    rpt++;
    len--;
  }

  int32_t v;
  memset(s, 0, sizeof(*s));
  if (!hidReadBits(rpt, len, L.x.bitOff, L.x.bits, L.x.isSigned, &v)) return false;
  s->dx = (int16_t)hidClamp(v, -32768, 32767);
  if (!hidReadBits(rpt, len, L.y.bitOff, L.y.bits, L.y.isSigned, &v)) return false;
  s->dy = (int16_t)hidClamp(v, -32768, 32767);

  for (int b = 0; b < L.buttonCount; b++)
    if (L.btnOff[b] != HID_NO_FIELD && hidReadBits(rpt, len, L.btnOff[b], 1, false, &v) && v)
      s->buttons |= (uint16_t)(1u << b);

  // Wheels are optional, and may be missing from a short report (boot mice).
  if (L.wheel.present() && hidReadBits(rpt, len, L.wheel.bitOff, L.wheel.bits, L.wheel.isSigned, &v))
    s->wheel = (int8_t)hidClamp(v, -128, 127);
  if (L.hwheel.present() && hidReadBits(rpt, len, L.hwheel.bitOff, L.hwheel.bits, L.hwheel.isSigned, &v))
    s->hwheel = (int8_t)hidClamp(v, -128, 127);
  return true;
}
