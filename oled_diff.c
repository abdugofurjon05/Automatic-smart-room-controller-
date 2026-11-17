/*
 * oled_diff.c - flush only the pages that look different (see oled_diff.h)
 */
#include <string.h>
#include "i2c.h"
#include "oled.h"
#include "oled_diff.h"

static uint32_t sent_hash[OLED_PAGES];
static uint8_t  known;                    /* bit p: sent_hash[p] is what the panel shows */
static uint32_t bytes, pages;
static uint8_t  buf[1 + OLED_W];          /* 0x40 + one page: static, off the task stack */

/* FNV-1a, 32 bits: a few cycles a byte, and two different pages that hash
 * the same are about one in four billion. */
static uint32_t hash(const uint8_t *p, uint32_t n)
{
    uint32_t h = 2166136261u;
    while (n--) { h ^= *p++; h *= 16777619u; }
    return h;
}

int oled_diff_flush(void)
{
    for (int p = 0; p < OLED_PAGES; p++) {
        const uint8_t *px = oled_page(p);
        uint32_t h = hash(px, OLED_W);
        if ((known & (1u << p)) && h == sent_hash[p]) { continue; }

        /* control byte 0x00 + window: columns 0..127, page p..p */
        const uint8_t win[7] = {0x00, 0x21, 0, OLED_W - 1, 0x22, (uint8_t)p, (uint8_t)p};
        int rc = i2c_write_read(OLED_ADDR, win, sizeof win, 0, 0);
        if (rc == I2C_OK) {
            buf[0] = 0x40;                     /* control byte: data follows */
            memcpy(&buf[1], px, OLED_W);
            rc = i2c_write_read(OLED_ADDR, buf, sizeof buf, 0, 0);
        }
        if (rc != I2C_OK) {
            known &= (uint8_t)~(1u << p);      /* unknown now: resend next time */
            return rc;
        }
        sent_hash[p] = h;
        known |= (uint8_t)(1u << p);
        bytes += sizeof win + sizeof buf;
        pages++;
    }
    return 0;
}

void     oled_diff_reset(void) { known = 0; }
uint32_t oled_diff_bytes(void) { return bytes; }
uint32_t oled_diff_pages(void) { return pages; }
