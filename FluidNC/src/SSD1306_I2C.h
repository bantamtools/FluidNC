
#pragma once

#include <OLEDDisplay.h>
#include "Machine/I2CBus.h"
#include "OledTextFit.h"  // font_table_lookup, FontLookupState
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>  // For memcpy in safe buffer implementation
#include <string>

#define OLED_USE_SAFE_BUFFER  // Comment out this line to use original buffer[-1] method

using namespace Machine;

class SSD1306_I2C : public OLEDDisplay {
public:
    // Panel brightness registers: contrast (0x81), precharge period (0xD9) and VCOM
    // deselect level (0xDB).
    struct PanelLevel {
        uint8_t contrast;
        uint8_t precharge;
        uint8_t vcom_detect;
    };
    static constexpr PanelLevel kFullLevel{0xCF, 0xF1, 0x40};
    // Soft dim: about a quarter of full contrast, other registers at full, so the
    // screen stays comfortably readable.
    static constexpr PanelLevel kSoftLevel{0x34, 0xF1, 0x40};
    static constexpr PanelLevel kDimLevel{0x01, 0x11, 0x00};
    // Screensaver level. The glider's multi-pixel cells stay visible at the dim level.
    static constexpr PanelLevel kSaverLevel = kDimLevel;

private:
    uint8_t _address;
    I2CBus* _i2c;
    long     _frequency;
    bool    _error = false;
    int     _num_retries;
    
    // Frame sent to the panel in place of the UI buffer; nullptr selects the UI buffer.
    const uint8_t* volatile _push_source = nullptr;

    // Pages of the push source not yet sent, bit p for page p. Used by the
    // single-buffered push, which has no copy of the panel to compare against.
    std::atomic<uint8_t> _source_dirty_pages{0};

    PanelLevel    _level = kFullLevel;
    volatile bool _level_pending = false;

    void sendLevelRegisters() {
        const PanelLevel level = _level;
        sendCommand(0x81);  // Set contrast
        sendCommand(level.contrast);
        sendCommand(0xD9);  // Set precharge period
        sendCommand(level.precharge);
        sendCommand(0xDB);  // Set VCOM deselect level
        sendCommand(level.vcom_detect);
    }

    uint32_t _next_display_ms = 0;
    static constexpr uint32_t MIN_DISPLAY_INTERVAL_MS = 50;  // 20 Hz max

public:
    volatile bool _refresh_needed = false;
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
        _refresh_needed = true;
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

    // Selects the frame that performDisplayUpdate() sends to the panel. The frame must be
    // the full display size and stay valid while selected. nullptr selects the UI buffer.
    void setPushSource(const uint8_t* frame) {
        _push_source = frame;
        if (frame) {
            _source_dirty_pages.store(0xFF);  // A newly selected frame is sent whole.
        }
    }

    // Marks pages of the push source as changed, bit p for page p, so the next
    // performDisplayUpdate() sends them.
    void markSourcePages(uint8_t pages) {
        _source_dirty_pages.fetch_or(pages);
    }

    // Applies a panel brightness level. The registers are written on the next
    // performDisplayUpdate() and re-sent as part of the register rotation.
    void setPanelLevel(const PanelLevel& level) {
        _level         = level;
        _level_pending = true;
        _refresh_needed = true;
    }

    void performDisplayUpdate(void) {
        if (_error) {
            return;
        }
        
        // Only proceed if refresh is actually needed
        if (!_refresh_needed) {
            return;
        }
        _refresh_needed = false;

        if (_level_pending) {
            _level_pending = false;
            sendLevelRegisters();
        }

        // Continuously reset display registers to prevent corruption
        // Sends one command group per refresh, cycling through all protective commands
        static uint8_t reset_step = 0;

        switch(reset_step) {
            case 0: 
                sendCommand(0x40);  // Display start line = 0 (prevents vertical offset)
                break;
            case 1: 
                sendCommand(0x20);  // Set memory addressing mode command
                sendCommand(0x00);  // Horizontal addressing mode (required for double buffering)
                break;
            case 2: 
                sendCommand(0x2E);  // Deactivate scroll (prevents scrolling artifacts)
                break;
            case 3: 
                sendCommand(0xA1);  // Segment remap = flipped (matches flipScreenVertically)
                break;
            case 4: 
                sendCommand(0xC8);  // COM scan direction = flipped (matches flipScreenVertically)
                break;
            case 5: 
                sendCommand(0xD3);  // Display offset command
                sendCommand(0x00);  // Display offset = 0 (prevents vertical shift)
                break;
            case 6: 
                sendCommand(0x21);  // Column address range command
                sendCommand(0x00);  // Start column = 0
                sendCommand(0x7F);  // End column = 127 (prevents horizontal clipping)
                break;
            case 7: 
                sendCommand(0x22);  // Page address range command
                sendCommand(0x00);  // Start page = 0
                sendCommand(0x07);  // End page = 7 (64px height, prevents vertical clipping)
                break;
            case 8:
                sendLevelRegisters();  // Brightness registers for the current level
                break;
        }

        if (++reset_step > 8) {
            reset_step = 0;  // Restart sequence after completing all steps
        }
        
        const int x_offset = (128 - this->width()) / 2;
#ifdef OLEDDISPLAY_DOUBLE_BUFFER
        uint8_t minBoundY = UINT8_MAX;
        uint8_t maxBoundY = 0;

        uint8_t minBoundX = UINT8_MAX;
        uint8_t maxBoundX = 0;
        uint8_t x, y;
        // Read the source once so a concurrent setPushSource() cannot yield a null frame.
        const uint8_t* push_source = _push_source;
        const uint8_t* src         = push_source ? push_source : buffer;

        // Calculate the Y bounding box of changes
        for (y = 0; y < (this->height() / 8); y++) {
            for (x = 0; x < this->width(); x++) {
                uint16_t pos = x + y * this->width();
                if (src[pos] != buffer_back[pos]) {
                    minBoundY = std::min(minBoundY, y);
                    maxBoundY = std::max(maxBoundY, y);
                    minBoundX = std::min(minBoundX, x);
                    maxBoundX = std::max(maxBoundX, x);
                }
            }
            yield();
        }

        // If the minBoundY wasn't updated, no changes were detected
        // Skip transmission to avoid unnecessary I2C traffic

        if (minBoundY == UINT8_MAX)
            return;

        sendCommand(COLUMNADDR);
        sendCommand(x_offset + minBoundX);  // column start address (0 = reset)
        sendCommand(x_offset + maxBoundX);  // column end address (127 = reset)

        sendCommand(PAGEADDR);
        sendCommand(minBoundY);  // page start address
        sendCommand(maxBoundY);  // page end address

        for (y = minBoundY; y <= maxBoundY; y++) {
#ifndef OLED_USE_SAFE_BUFFER
            if (push_source == nullptr) {
                // ORIGINAL METHOD: Direct buffer manipulation (has buffer[-1] bug when minBoundX=0)
                uint8_t* start = &buffer[(minBoundX + y * this->width()) - 1];
                uint8_t  save  = *start;

                *start = 0x40;  // control
                int write_result = _i2c->write(_address, start, (maxBoundX - minBoundX) + 1 + 1);
                *start = save;

                // Only update buffer_back after successful I2C write to prevent corruption
                if (write_result >= 0) {
                    uint16_t data_width = (maxBoundX - minBoundX) + 1;
                    uint16_t page_start_pos = minBoundX + y * this->width();

                    // OPTIMIZED VERSION: Use 64-bit operations for better performance
                    uint8_t* src_ptr = &buffer[page_start_pos];
                    uint8_t* dst_ptr = &buffer_back[page_start_pos];

                    // Copy 8 bytes at a time where possible
                    uint16_t fast_copies = data_width / 8;
                    uint64_t* src64 = (uint64_t*)src_ptr;
                    uint64_t* dst64 = (uint64_t*)dst_ptr;

                    for (uint16_t i = 0; i < fast_copies; i++) {
                        dst64[i] = src64[i];
                    }

                    // Handle remaining bytes
                    uint16_t remainder_start = fast_copies * 8;
                    for (uint16_t i = remainder_start; i < data_width; i++) {
                        dst_ptr[i] = src_ptr[i];
                    }

                    // SIMPLE/DIRECT VERSION (commented out for reference):
                    // Just copy the transmitted region byte-by-byte:
                    // for (uint16_t i = 0; i < data_width; i++) {
                    //     buffer_back[page_start_pos + i] = buffer[page_start_pos + i];
                    // }
                    // Or even simpler using memcpy:
                    // memcpy(&buffer_back[page_start_pos], &buffer[page_start_pos], data_width);
                }
            } else
#endif
            {
                // SAFE METHOD: Use separate buffer for I2C transfer to avoid buffer[-1] access
                static uint8_t i2c_buffer[129]; // Max width (128) + 1 control byte

                uint16_t data_width = (maxBoundX - minBoundX) + 1;

                // Set control byte at beginning of transfer buffer
                i2c_buffer[0] = 0x40;

                // Copy display data after control byte
                uint16_t buffer_offset = minBoundX + y * this->width();
                memcpy(&i2c_buffer[1], &src[buffer_offset], data_width);

                // Send the complete packet
                int write_result = _i2c->write(_address, i2c_buffer, data_width + 1);

                // Only update buffer_back after successful I2C write to prevent corruption
                if (write_result >= 0) {
                    // OPTIMIZED VERSION: Use 64-bit operations for better performance
                    uint16_t page_start_pos = minBoundX + y * this->width();

                    // Fast copy using 64-bit unions where possible
                    union {
                        uint8_t  bytes[8];
                        uint64_t qword;
                    } fast_copy;

                    const uint8_t* src_ptr = &src[page_start_pos];
                    uint8_t* dst_ptr = &buffer_back[page_start_pos];

                    // Copy 8 bytes at a time where possible
                    uint16_t fast_copies = data_width / 8;
                    const uint64_t* src64 = (const uint64_t*)src_ptr;
                    uint64_t* dst64 = (uint64_t*)dst_ptr;

                    for (uint16_t i = 0; i < fast_copies; i++) {
                        dst64[i] = src64[i];
                    }

                    // Handle remaining bytes
                    uint16_t remainder_start = fast_copies * 8;
                    for (uint16_t i = remainder_start; i < data_width; i++) {
                        dst_ptr[i] = src_ptr[i];
                    }

                    // SIMPLE/DIRECT VERSION (commented out for reference):
                    // Just copy the transmitted region byte-by-byte:
                    // for (uint16_t i = 0; i < data_width; i++) {
                    //     buffer_back[page_start_pos + i] = src[page_start_pos + i];
                    // }
                    // Or even simpler using memcpy:
                    // memcpy(&buffer_back[page_start_pos], &src[page_start_pos], data_width);
                }
            }
        }
#else
        // A selected push source is sent page by page, only the pages marked as
        // changed, through a transfer buffer that holds the control byte.
        const uint8_t* push_source = _push_source;
        if (push_source) {
            const uint8_t pages = _source_dirty_pages.exchange(0);
            const int     w     = this->width();
            static uint8_t page_buffer[129];  // Control byte + one 128-column page
            for (uint8_t page = 0; page < (this->height() / 8); page++) {
                if (!(pages & (1u << page))) {
                    continue;
                }
                sendCommand(COLUMNADDR);
                sendCommand(x_offset);
                sendCommand(x_offset + (w - 1));
                sendCommand(PAGEADDR);
                sendCommand(page);
                sendCommand(page);
                page_buffer[0] = 0x40;  // control
                memcpy(&page_buffer[1], &push_source[page * w], w);
                if (_i2c->write(_address, page_buffer, w + 1) < 0) {
                    _source_dirty_pages.fetch_or(static_cast<uint8_t>(1u << page));  // Retry next push
                }
            }
            return;
        }

        sendCommand(COLUMNADDR);
        sendCommand(x_offset);                        // column start address (0 = reset)
        sendCommand(x_offset + (this->width() - 1));  // column end address (127 = reset)

        sendCommand(PAGEADDR);
        sendCommand(0x0);  // page start address (0 = reset)

        if (geometry == GEOMETRY_128_64) {
            sendCommand(0x7);
        } else if (geometry == GEOMETRY_128_32) {
            sendCommand(0x3);
        }

        buffer[-1] = 0x40;  // control
        _i2c->write(_address, &buffer[-1], displayBufferSize + 1);
#endif
    }

private:
    // The full-frame flush above writes the I2C control byte to buffer[-1] and
    // sends from there, so the library must allocate a prefix before the frame
    // (it adds this offset on allocate and subtracts it on free). 8 rather than 1
    // keeps the frame 8-byte aligned for the uint64_t writers in OLED.cpp.
    int getBufferOffset(void) { return 8; }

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
