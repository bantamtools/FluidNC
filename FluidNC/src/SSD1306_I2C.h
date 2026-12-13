
#pragma once

#include <OLEDDisplay.h>
#include "Machine/I2CBus.h"
#include "OledFlush.h"
#include "OledTextFit.h"  // font_table_lookup, FontLookupState
#include <cstdint>
#include <string>

using namespace Machine;

class SSD1306_I2C : public OLEDDisplay {
public:
    // Panel brightness registers: contrast (0x81), precharge period (0xD9) and VCOM
    // deselect level (0xDB).
    using PanelLevel = oledflush::Level;
    static constexpr PanelLevel kFullLevel = oledflush::kDefaultLevel;  // {0xCF, 0xF1, 0x40}
    // Soft dim: about a quarter of full contrast, other registers at full, so the
    // screen stays comfortably readable.
    static constexpr PanelLevel kSoftLevel { 0x34, 0xF1, 0x40 };
    static constexpr PanelLevel kDimLevel { 0x01, 0x11, 0x00 };
    // Screensaver level. The glider's multi-pixel cells stay visible at the dim level.
    static constexpr PanelLevel kSaverLevel = kDimLevel;

private:
    uint8_t _address;
    I2CBus* _i2c;
    long     _frequency;
    bool    _error = false;
    int     _num_retries;

    oledflush::Flusher _flush;  // bounded, incremental flush state ( D)

    // Frame sent to the panel in place of the UI buffer (the screensaver's);
    // nullptr selects the UI buffer. Flushing task only.
    const uint8_t* _push_source = nullptr;

    // The frame the flusher sends: the push source if one is selected, else
    // the UI buffer the drawers produce.
    oledflush::Geometry geometry() {
        const uint8_t* src = _push_source ? _push_source : buffer;
        return oledflush::Geometry { src, this->width(), static_cast<uint8_t>(this->height() / 8),
                                     static_cast<uint8_t>((128 - this->width()) / 2) };
    }

    static int i2cWrite(void* ctx, const uint8_t* data, size_t len) {
        SSD1306_I2C* self = static_cast<SSD1306_I2C*>(ctx);
        return self->_i2c->write(self->_address, data, len);
    }

public:
    SSD1306_I2C(uint8_t address, OLEDDISPLAY_GEOMETRY g, I2CBus* i2c, int frequency) :
        _address(address), _i2c(i2c), _frequency(frequency), _error(false) {
        setGeometry(g);
    }

    bool connect() {
#if 0
        if (_frequency != -1) {
            _i2c->frequency(_frequency);
        }
#endif
        return true;
    }

    void display(void) {
        if (_error) {
            return;
        }

        // Mark that display needs refresh - don't do actual I2C work here
        _flush.request();
    }

    // Draws s in white with the left edge of its first glyph at x and its top
    // at y, using the given font. The display's text alignment, current font,
    // draw color and font lookup state are shared by every task that paints
    // the screen, and another task can change them in the middle of a
    // drawString(). This reads none of them, so the text lands where the caller
    // placed it. Glyphs are decoded and blitted as drawString() does.
    void drawStringAt(int16_t x, int16_t y, const std::string& s, const uint8_t* font) {
        const uint8_t  height         = pgm_read_byte(font + HEIGHT_POS);
        const uint8_t  first_char     = pgm_read_byte(font + FIRST_CHAR_POS);
        const uint16_t jump_table_len = pgm_read_byte(font + CHAR_NUM_POS) * JUMPTABLE_BYTES;
        const uint8_t  raster_height  = 1 + ((height - 1) >> 3);  // bytes per glyph column
        const int      y_offset       = y & 7;                    // bit offset within a page
        const int      w              = this->width();

        FontLookupState lookup;
        int             cursor_x = x;
        for (char c : s) {
            const uint8_t code = static_cast<uint8_t>(font_table_lookup(lookup, static_cast<uint8_t>(c)));
            if (code == 0 || code < first_char) {
                continue;  // inside a multi-byte sequence, a dropped byte, or not in the font
            }
            const uint8_t* entry      = font + JUMPTABLE_START + (code - first_char) * JUMPTABLE_BYTES;
            const uint8_t  msb        = pgm_read_byte(entry);
            const uint8_t  lsb        = pgm_read_byte(entry + JUMPTABLE_LSB);
            const uint8_t  byte_count = pgm_read_byte(entry + JUMPTABLE_SIZE);
            const uint8_t  advance    = pgm_read_byte(entry + JUMPTABLE_WIDTH);
            if (!(msb == 255 && lsb == 255)) {  // 0xFFFF marks a glyph with no pixels
                const uint8_t* glyph = font + JUMPTABLE_START + jump_table_len + ((msb << 8) + lsb);
                for (uint16_t i = 0; i < byte_count; i++) {
                    const uint8_t bits  = pgm_read_byte(glyph + i);
                    const int     col   = cursor_x + i / raster_height;
                    const int     index = col + ((y >> 3) + i % raster_height) * w;
                    if (col < 0 || col >= w || index < 0 || index >= displayBufferSize) {
                        continue;
                    }
                    buffer[index] |= bits << y_offset;
                    if (y_offset != 0 && index < displayBufferSize - w) {
                        buffer[index + w] |= bits >> (8 - y_offset);
                    }
                }
            }
            cursor_x += advance;
        }
    }

    // Selects the frame the flush sends. The frame must be the full display size
    // and stay valid while selected; nullptr selects the UI buffer. Every page's
    // sent hash is forgotten, so the newly selected frame is sent whole (a page
    // at a time, by the poller). Flushing task only.
    void setPushSource(const uint8_t* frame) {
        _push_source = frame;
        _flush.invalidateAll();
    }

    // The push source changed in the pages of `pages` (bit p for page p). The
    // flusher finds the changed pages itself by hash, so this only requests a
    // flush. Any task.
    void markSourcePages(uint8_t pages) {
        if (pages) {
            _flush.request();
        }
    }

    // Applies a panel brightness level. The flusher sends the registers in its
    // next command transaction and keeps re-sending them in its protective
    // rotation. Flushing task only.
    void setPanelLevel(const PanelLevel& level) { _flush.setLevel(level); }

    // True while a frame is requested or only partly on the panel.
    bool refreshNeeded() const { return !_error && _flush.needsRefresh(); }

    // True while a frame is partly sent; the caller skips its frame-rate
    // throttle so the remaining pages follow on the next passes.
    bool midFrame() const { return _flush.midFrame(); }

    //  D: one bounded flush slice. Sends at most one changed page (one
    // command and one data transaction, about 140 bytes, under 2 ms at 800
    // kHz) and never delays or retries in place: a failed write leaves its
    // page dirty for a later call. Runs on the poller during motion, so it
    // must stay bounded. See OledFlush.h.
    oledflush::Outcome performDisplayUpdate(void) {
        if (_error) {
            return oledflush::Outcome::Idle;
        }
        // The library is built with OLEDDISPLAY_REDUCE_MEMORY (no
        // buffer_back), so the flusher tracks changed pages by hash. Its own
        // transmit buffer replaces the old buffer[-1] control-byte write,
        // which landed one byte before the malloc'd framebuffer.
        oledflush::Outcome r = _flush.step(geometry(), &SSD1306_I2C::i2cWrite, this);
        if (r == oledflush::Outcome::Disabled) {
            log_error("OLED failed to respond");
            _error = true;
        }
        return r;
    }

    // Re-send one unchanged page (rotating), to heal a glitched panel. See
    // oledflush::Flusher::refreshOnePage. Flushing task only.
    void refreshOnePage(void) {
        if (_error) {
            return;
        }
        _flush.refreshOnePage(geometry());
    }

    // Whole-frame flush for the paths that run with no poller to finish the
    // job: boot, the WiFi setup screens before polling starts, and the
    // reboot paths after vTaskSuspend(pollingTask). Never during motion.
    // A failed write is retried after 100 ms, as sendCommand did.
    void flushNow(void) {
        for (int i = 0; i < 2 * oledflush::kMaxPages + oledflush::kMaxFailStreak && refreshNeeded(); ++i) {
            if (performDisplayUpdate() == oledflush::Outcome::Failed) {
                delay_ms(100);
            }
        }
    }

private:
    // The library allocates this many bytes before the frame (it adds the offset
    // on allocate and subtracts it on free). Nothing writes there now: the
    // flusher sends from its own transmit buffer, not from buffer[-1]. 8 is
    // kept (HC-02) so the frame stays 8-byte aligned for the uint64_t writers
    // in OLED.cpp.
    int getBufferOffset(void) { return 8; }

    // Single commands from the display library's init path (sendInitCommands,
    // flipScreenVertically, setContrast): boot only. The flush never comes
    // here, so this retry-with-delay never runs during motion; the flush
    // retries on later passes instead (see performDisplayUpdate).
    inline void sendCommand(uint8_t command) __attribute__((always_inline)) {
        if (_error) {
            return;
        }
        uint8_t _data[2];
        _data[0] = 0x80;  // control
        _data[1] = command;
        _num_retries = 0;
        while ((_i2c->write(_address, _data, sizeof(_data)) < 0) && (_num_retries < 3)) {
            log_debug("OLED is not responding, retrying...");
            _num_retries++;
            delay_ms(100);
        }
        if (_num_retries == 3) { // May want to initialize some sort of recovery if this condition is reached.
            log_error("OLED failed to respond");
            _error = true;
        }
    }
};
