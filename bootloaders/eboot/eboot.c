/* Copyright (c) 2015-2016 Ivan Grokhotkov. All rights reserved.
 * This file is part of eboot bootloader.
 *
 * Redistribution and use is permitted according to the conditions of the
 * 3-clause BSD license to be found in the LICENSE file.
 */


#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "flash.h"
#include "eboot_command.h"
#include <uzlib.h>


#define SWRST do { (*((volatile uint32_t*) 0x60000700)) |= 0x80000000; } while(0);

/*
  After Power Enable Pin, EXT_RST, or HWDT event, at "main()" in eboot, WDT is
  disabled. Key WDT hardware registers are zero.

  After "ESP.restart()" and other soft restarts, at "main()" in eboot, WDT is enabled.

  References for the under-documented ets_wdt_* API
    https://mongoose-os.com/blog/esp8266-watchdog-timer/
    http://cholla.mmto.org/esp8266/bootrom/boot.txt

  After looking at esp8266-watchdog-timer some more, `ets_wdt_enable(4, 12, 12)`
  is good for eboot's needs. From a ".map" the NON-OS SDK does not use the
  ets_wdt_* APIs, so our choices are not too critical.
  The SDK will set up the WDT as it wants it.

  A rationale for keeping the "ets_wdt_enable()" line, if the system is not
  stable during a "soft restart," the HWDT would provide a recovery reboot.
*/
extern void ets_wdt_enable(uint32_t mode, uint32_t arg1, uint32_t arg2);
/*
  "ets_wdt_disable"

  Diables WDT, then feeds the dog.
  For current modes other than 1 or 2, returns the current mode.
  For current mode 1, calls ets_timer_disarm, then return the current mode.
  For current mode 2, calls ets_isr_mask, then return the current mode.

  I always see a return value of 0xFFFFFFFF.

  The return value would normally be used with ets_wdt_restore; however, that is
  not an option since a valid prior call to ets_wdt_enable() may not have been done.
*/
extern uint32_t ets_wdt_disable(void);

int print_version(const uint32_t flash_addr)
{
    uint32_t ver;
    if (SPIRead(flash_addr + APP_START_OFFSET + sizeof(image_header_t) + sizeof(section_header_t), &ver, sizeof(ver))) {
        return 1;
    }
    ets_printf("v%08x\n", ver);
    return 0;
}

int load_app_from_flash_raw(const uint32_t flash_addr)
{
    image_header_t image_header;
    uint32_t pos = flash_addr + APP_START_OFFSET;

    if (SPIRead(pos, &image_header, sizeof(image_header))) {
        return 1;
    }
    pos += sizeof(image_header);


    for (uint32_t section_index = 0;
        section_index < image_header.num_segments;
        ++section_index)
    {
        section_header_t section_header = {0};
        if (SPIRead(pos, &section_header, sizeof(section_header))) {
            return 2;
        }
        pos += sizeof(section_header);

        const uint32_t address = section_header.address;

        bool load = false;

        if (address < 0x40000000) {
            load = true;
        }

        // The final IRAM size, once boot has completed, can be either 32K or 48K.
        // Allow for the higher in range testing.
        if (address >= 0x40100000 && address < 0x4010C000) {
            load = true;
        }

        if (address >= 0x60000000) {
            load = true;
        }

        if (!load) {
            pos += section_header.size;
            continue;
        }

        if (SPIRead(pos, (void*)address, section_header.size))
            return 3;

        pos += section_header.size;
    }

    asm volatile("" ::: "memory");
    asm volatile ("mov.n a1, %0\n"
        "mov.n a3, %1\n"
        "jx a3\n" : : "r" (0x3ffffff0), "r" (image_header.entry) );

    __builtin_unreachable(); // Save a few bytes by letting GCC know no need to pop regs/return
    return 0;
}

uint8_t read_flash_byte(const uint32_t addr)
{
    uint8_t __attribute__((aligned(4))) buff[4];
    SPIRead(addr & ~3, buff, 4);
    return buff[addr & 3];
}
unsigned char __attribute__((aligned(4))) uzlib_flash_read_cb_buff[4096];
uint32_t uzlib_flash_read_cb_addr;
int uzlib_flash_read_cb(struct uzlib_uncomp *m)
{
    m->source = uzlib_flash_read_cb_buff;
    m->source_limit = uzlib_flash_read_cb_buff + sizeof(uzlib_flash_read_cb_buff);
    SPIRead(uzlib_flash_read_cb_addr, uzlib_flash_read_cb_buff, sizeof(uzlib_flash_read_cb_buff));
    uzlib_flash_read_cb_addr += sizeof(uzlib_flash_read_cb_buff);
    return *(m->source++);
}

unsigned char gzip_dict[32768];
uint8_t buffer[FLASH_SECTOR_SIZE];  // off the stack, like the others: copy_raw()'s
uint8_t buffer2[FLASH_SECTOR_SIZE]; // frame stays small, and so does its code
struct uzlib_uncomp m_uncomp;

/*
  The copy journal.

  The command arrives in RTC memory, which a power cut clears. A cut while
  copy_raw() overwrites the app would leave half an app and no command to
  finish it. So before it writes anything, eboot keeps the command in a
  journal in flash, and marks each destination sector there once written.
  A start with no RTC command but an open journal carries the copy on.

  Where: the SDK keeps its settings in the last three sectors of the flash,
  two copies and a flag whose first byte names the live one (0: the first).
  The journal takes the other copy, which the SDK never reads and erases
  before it next saves there. The end of the flash is the chip's own (its
  JEDEC id), as FLASH_MAP_SUPPORT finds it, since an autoflash build's
  header says 16M whatever the chip.

  Each word is written once between erases, as PUYA chips need. The command
  is read back before the RTC command is cleared. A resume first checks
  that the last sector marked still holds what the copy wrote there: if
  not, the flash was written since (a serial upload), and the journal is
  closed unused.
*/
struct journal {
    struct eboot_command cmd; // as it came, magic and crc32 included
    uint32_t closed;          // 0xffffffff while copying, then 0
    uint32_t done[];          // per destination sector: 0xffffffff, 0 once written
};

uint32_t journal; // the journal's flash address while it is open, else 0

struct flash_chip {
    uint32_t device_id;
    uint32_t chip_size;
};
extern struct flash_chip *flashchip; // the ROM's: its SPI* calls stop at chip_size

static uint32_t journal_find(void)
{
    volatile uint32_t *spi0 = (volatile uint32_t *)0x60000200;
    spi0[0] = 1 << 28; // SPI_FLASH_RDID
    while (spi0[0]) {}
    const uint32_t bits = (spi0[16] >> 16) & 0xff; // capacity, log2 bytes, in W0
    if (bits < 19 || bits > 24) { // 512K to 16M
        return 0;
    }
    // A header's size past the id's (16M, an autoflash build's, aside):
    // the id under-reports, and the journal might lie in the build's flash
    static const uint8_t header_bits[16] = {19, 18, 20, 21, 22, 21, 22, 0xff, 23, 0,
                                            0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    if (header_bits[read_flash_byte(3) >> 4] > bits) {
        return 0;
    }
    const uint32_t end = 1 << bits;
    if (flashchip->chip_size < end) {
        flashchip->chip_size = end;
    }
    return end - (read_flash_byte(end - FLASH_SECTOR_SIZE) ? 3 : 2) * FLASH_SECTOR_SIZE;
}

const uint32_t zero = 0;

// Clears a journal word: each is written once between erases
static void __attribute__((noinline)) journal_clear(const uint32_t addr)
{
    SPIWrite(addr, (void *)&zero, sizeof(zero));
}

static void journal_close(void)
{
    journal_clear(journal + offsetof(struct journal, closed));
    journal = 0;
}

// Kept out of main(): inlined there, it takes a few more bytes
static int __attribute__((noinline)) copy_raw(const uint32_t src_addr,
                                              const uint32_t dst_addr,
                                              const uint32_t size,
                                              const bool gzip,
                                              const bool verify)
{
    // require regions to be aligned
    if ((src_addr & 0xfff) != 0 ||
        (dst_addr & 0xfff) != 0) {
        return 1;
    }

    const uint32_t buffer_size = FLASH_SECTOR_SIZE;
    int32_t left = ((size+buffer_size-1) & ~(buffer_size-1));
    uint32_t saddr = src_addr;
    uint32_t daddr = dst_addr;
    // a gzip copy into its own source: a resume must not write there
    bool check = gzip && dst_addr < src_addr + size;
    uint32_t mark = journal + offsetof(struct journal, done);
    int stale = 0;

    if (gzip) {
        // Find real size as encoded at the end
        left = read_flash_byte(saddr + size - 4);
        left += read_flash_byte(saddr + size - 3)<<8;
        left += read_flash_byte(saddr + size - 2)<<16;
        left += read_flash_byte(saddr + size - 1)<<24;

        uzlib_init();

        /* all 3 fields below must be initialized by user */
        m_uncomp.source = NULL;
        m_uncomp.source_limit = NULL;
        uzlib_flash_read_cb_addr = src_addr;
        m_uncomp.source_read_cb = uzlib_flash_read_cb;
        uzlib_uncompress_init(&m_uncomp, gzip_dict, sizeof(gzip_dict));

        int res = uzlib_gzip_parse_header(&m_uncomp);
        if (res != TINF_OK) {
            return 5; // Error uncompress header read
        }
    }
    while (left > 0) {
        if (!gzip) {
            if (SPIRead(saddr, buffer, buffer_size)) {
                return 3;
            }
        } else {
            m_uncomp.dest_start = buffer;
            m_uncomp.dest = buffer;
            int to_read = (left > buffer_size) ? buffer_size : left;
            m_uncomp.dest_limit = buffer + to_read;
            int res = uzlib_uncompress(&m_uncomp);
            if ((res != TINF_DONE) && (res != TINF_OK)) {
                return 6;
            }
            // Fill any remaining with 0xff
            for (int i = to_read; i < buffer_size; i++) {
                buffer[i] = 0xff;
            }
        }
        if (verify) {
            if (SPIRead(daddr, buffer2, buffer_size)) {
                return 4;
            }
            if (memcmp(buffer, buffer2, buffer_size)) {
                return 9;
            }
        } else {
            uint32_t todo = 0xffffffff;
            if (journal) {
                if (mark == journal + FLASH_SECTOR_SIZE || daddr == journal) {
                    journal_close(); // too long to keep, or copying over it
                } else {
                    SPIRead(mark, &todo, sizeof(todo));
                }
            }
            // A sector the journal has written already is skipped. Where a
            // resumed copy starts writing, the last sector skipped must hold
            // what the copy wrote there, or the flash is not the journal's.
            // A gzip stream starts again from its head, which must be whole:
            // so no sector written up to this one may lie in the source.
            bool skip = (todo != 0xffffffff);
            if (!skip) {
                if (stale) {
                    return 8;
                }
                if (check) {
                    check = false;
                    if (daddr + buffer_size > src_addr) {
                        return 7;
                    }
                }
            }
            // Special treatment for address 0 (bootloader).  Only erase and
            // rewrite if the data is different (i.e. very rarely).
            if (daddr == 0 || skip) {
                if (SPIRead(daddr, buffer2, buffer_size)) {
                    return 4;
                }
                int differs = memcmp(buffer2, buffer, buffer_size);
                if (skip) {
                    // raw: its source, which the copy has not reached, as
                    // Updater stages an update above the running sketch;
                    // gzip: the stream inflated again
                    stale = differs;
                } else if (!differs) {
                    ets_putc('B'); // Note we skipped the bootloader in output
                    skip = true;   // And skip erase/write
                }
            }
            if (!skip) {
                if (SPIEraseSector(daddr/buffer_size)) {
                   return 2;
                }
                if (SPIWrite(daddr, buffer, buffer_size)) {
                    return 4;
                }
            }
            if (journal && todo == 0xffffffff) {
                journal_clear(mark);
            }
        }
        mark += sizeof(uint32_t);
        saddr += buffer_size;
        daddr += buffer_size;
        left  -= buffer_size;
    }

    return 0;
}

int main()
{
    int res = 9;
    bool clear_cmd = false;
    struct journal jh; // the command, and the journal's closed word after it

// BSS init commented out for now to save space.  If any static variables set
// to 0 are used, need to uncomment it or else the BSS will not be cleared and
// the static vars will power on with random values.
#if 0
    // Clear BSS ourselves, we don't have handy C runtime
    extern char _bss_start;
    extern char _bss_end;
    ets_bzero(&_bss_start, &_bss_end - &_bss_start);
#endif

    print_version(0);

    journal = journal_find();
    if (eboot_command_read(&jh.cmd) == 0) {
        // valid command was passed via RTC_MEM
        clear_cmd = true;
        ets_putc('@');
    } else if (journal &&
               SPIRead(journal, &jh, sizeof(jh)) == 0 &&
               jh.closed == 0xffffffff &&
               eboot_command_check(&jh.cmd) == 0) {
        // a copy the power was cut during
        ets_putc('J');
    } else {
        // no valid command found
        jh.cmd.action = ACTION_LOAD_APP;
        jh.cmd.args[0] = 0;
        ets_putc('~');
    }

    if (jh.cmd.action == ACTION_COPY_RAW) {
        ets_printf("cp:");

        ets_wdt_disable();
        if (clear_cmd) {
            // Check if we are uncompressing a GZIP upload or not. The
            // journal's copy of the command keeps the answer, as a resumed
            // copy may have written over the head of the stream.
            jh.cmd.args[3] = (read_flash_byte(jh.cmd.args[0]) == 0x1f) && (read_flash_byte(jh.cmd.args[0] + 1) == 0x8b);
            jh.cmd.crc32 = eboot_command_calculate_crc32(&jh.cmd);
            // the source must end below the journal, whose writes would spoil it
            if (!journal ||
                jh.cmd.args[0] + jh.cmd.args[2] > journal ||
                SPIEraseSector(journal / FLASH_SECTOR_SIZE)) {
                journal = 0;
            } else if (SPIWrite(journal, &jh.cmd, sizeof(jh.cmd)) ||
                // read back: a write that silently failed (a protected
                // sector) leaves the RTC command in charge, as before
                SPIRead(journal + offsetof(struct eboot_command, crc32), &jh.closed, sizeof(jh.closed)) ||
                jh.closed != jh.cmd.crc32) {
                // a write that reported an error may still have left a
                // valid command: close it, or a later start would redo
                // the copy from it
                journal_close();
            } else {
                // the journal carries the command from here on
                eboot_command_clear();
                clear_cmd = false;
            }
        }
        res = copy_raw(jh.cmd.args[0], jh.cmd.args[1], jh.cmd.args[2], jh.cmd.args[3], false);
        if (journal) {
            journal_close();
        }
        ets_wdt_enable(4, 12, 12);  // WDT about 13 secs.

        ets_printf("%d\n", res);
#if 0
	//devyte: this verify step below (cmp:) only works when the end of copy operation above does not overwrite the
	//beginning of the image in the empty area, see #7458. Disabling for now.
        //TODO: replace the below verify with hash type, crc, or similar.
        // Verify the copy
        ets_printf("cmp:");
        if (res == 0) {
            ets_wdt_disable();
            res = copy_raw(jh.cmd.args[0], jh.cmd.args[1], jh.cmd.args[2], jh.cmd.args[3], true);
            ets_wdt_enable();
            }

        ets_printf("%d\n", res);
#endif
        if (res == 0) {
            jh.cmd.action = ACTION_LOAD_APP;
            jh.cmd.args[0] = jh.cmd.args[1];
        }
    }

    if (clear_cmd) {
        eboot_command_clear();
    }

    if (jh.cmd.action == ACTION_LOAD_APP) {
        ets_printf("ld\n");
        res = load_app_from_flash_raw(jh.cmd.args[0]);
        // We will get to this only on load fail
        ets_printf("e:%d\n", res);
    }

    if (res) {
        SWRST;
    }

    while(true){}

    __builtin_unreachable();
    return 0;
}
