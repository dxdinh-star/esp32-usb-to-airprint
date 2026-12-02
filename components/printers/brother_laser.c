// Brother laser printers that take Brother's own compressed raster inside PJL
// (the format the open source "brlaser" driver writes): DCP/MFC-L27xx, HL-L23xx...
//
//   PJL header (resolution, paper, tray ...), ESC*b1030m, then per page bands of
//   64 lines, each line delta-coded against the previous one (brother_enc.c).
//
// The page raster arrives from the AirPrint layer at 300 dpi (RS300) and is
// converted to 1 bit here: crisp black/white at both ends, an 8x8 Bayer dither in
// between, then doubled to the 600 dpi the printer is driven at.
//
// brother_enc.c is a C port of brlaser's job.cc/line.cc/block.h (GPL-2.0-or-later,
// (c) 2013 Peter De Wachter): firmware images containing it are GPL.
// Verified byte for byte against brlaser and on a Brother MFC-L2701D (USB 04f9:0373).
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "brother_enc.h"
#include "mono.h"
#include "printer_driver.h"

#define OUT_DPI 600     // what the printer is driven at, whatever the source dpi

static const printer_paper_t PAPERS[] = {
    {"A4", "iso_a4_210x297mm", 21000, 29700},
    {"Letter", "na_letter_8.5x11in", 21590, 27940},
    {"Legal", "na_legal_8.5x14in", 21590, 35560},
};
// the PJL "SET PAPER" name of each
static const char *const PJL_PAPER[] = {"A4", "LETTER", "LEGAL"};

typedef struct {
    const printer_io_t *io;
    br_job_t *br;
    int scale;                  // output dots per source pixel
    int paper;
    int err;
    int src_w, bpp, bytes1, bytes_out;
    uint8_t *bits;              // the source line as 1 bit per pixel
    uint8_t *out;               // the same at OUT_DPI
    bool in_page;
} job_t;

static int sink(void *ctx, const uint8_t *data, size_t len)
{
    job_t *j = ctx;
    if (!data)
        return 0;               // flush: the USB layer flushes at the end of the job
    if (j->err || j->io->write(j->io->ctx, data, len) < 0) {
        j->err = -1;
        return -1;
    }
    return 0;
}

static void *job_begin(const printer_driver_t *d, const printer_io_t *io, int dpi, int paper)
{
    (void)d;
    if (paper < 0 || paper >= (int)(sizeof(PAPERS) / sizeof(PAPERS[0])))
        paper = 0;
    job_t *j = calloc(1, sizeof(*j));
    if (!j)
        return NULL;
    j->io = io;
    j->paper = paper;
    j->scale = (OUT_DPI + dpi / 2) / (dpi > 0 ? dpi : OUT_DPI);
    if (j->scale < 1)
        j->scale = 1;
    j->br = br_job_new(sink, j, "airprint");
    if (!j->br) {
        free(j);
        return NULL;
    }
    return j;
}

// bit i of out = 1 if source pixel i is black: crisp at both ends, ordered dither between
static void pack1(const job_t *j, const uint8_t *px, int y)
{
    memset(j->bits, 0, (size_t)j->bytes1);
    const uint8_t *row = MONO_BAYER8[y & 7];
    for (int x = 0; x < j->src_w; x++) {
        int g;
        if (j->bpp == 3) {
            const uint8_t *p = px + (size_t)x * 3;
            g = (p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8;
        } else {
            g = px[x];
        }
        if (g < 40 || (g <= 215 && g < row[x & 7] * 4 + 2))
            j->bits[x >> 3] |= (uint8_t)(0x80 >> (x & 7));
    }
}

static uint16_t s_x2[256];      // a byte with every bit doubled
static void init_x2(void)
{
    if (s_x2[1])
        return;
    for (int b = 0; b < 256; b++) {
        uint16_t v = 0;
        for (int i = 0; i < 8; i++)
            if (b & (0x80 >> i))
                v |= (uint16_t)(3u << (14 - 2 * i));
        s_x2[b] = v;
    }
}

// j->bits (1 bit/pixel) into j->out at `scale` dots per pixel
static void expand(const job_t *j)
{
    memset(j->out, 0, (size_t)j->bytes_out);
    if (j->scale == 1) {
        memcpy(j->out, j->bits, (size_t)j->bytes1 < (size_t)j->bytes_out ? (size_t)j->bytes1 : (size_t)j->bytes_out);
    } else if (j->scale == 2) {
        for (int i = 0; i < j->bytes1 && 2 * i + 1 < j->bytes_out + 1; i++) {
            uint16_t v = s_x2[j->bits[i]];
            j->out[2 * i] = (uint8_t)(v >> 8);
            if (2 * i + 1 < j->bytes_out)
                j->out[2 * i + 1] = (uint8_t)v;
        }
    } else {
        int max = j->bytes_out * 8;
        for (int x = 0; x < j->src_w; x++)
            if (j->bits[x >> 3] & (0x80 >> (x & 7)))
                for (int k = 0, o = x * j->scale; k < j->scale && o + k < max; k++)
                    j->out[(o + k) >> 3] |= (uint8_t)(0x80 >> ((o + k) & 7));
    }
}

static void free_page(job_t *j)
{
    free(j->bits);
    free(j->out);
    j->bits = j->out = NULL;
}

static int page_begin(void *job, int src_w, int src_h, int bytes_pp)
{
    job_t *j = job;
    (void)src_h;
    init_x2();
    free_page(j);
    j->src_w = src_w;
    j->bpp = bytes_pp;
    j->bytes1 = (src_w + 7) / 8;
    j->bytes_out = (src_w * j->scale + 7) / 8;
    if (j->bytes_out > 4000)
        return 1;               // wider than the encoder's lines
    j->bits = malloc((size_t)j->bytes1);
    j->out = malloc((size_t)j->bytes_out);
    if (!j->bits || !j->out)
        return 1;
    br_page_params_t pp = {.num_copies = 1, .resolution = OUT_DPI, .duplex = false, .economode = false,
                           .sourcetray = "AUTO", .mediatype = "REGULAR", .papersize = PJL_PAPER[j->paper]};
    if (br_page_begin(j->br, &pp, j->bytes_out))
        return 1;
    j->in_page = true;
    return j->err ? 1 : 0;
}

static int page_line(void *job, int y, const uint8_t *px)
{
    job_t *j = job;
    if (!px) {
        memset(j->out, 0, (size_t)j->bytes_out);
    } else {
        pack1(j, px, y);
        expand(j);
    }
    for (int s = 0; s < j->scale; s++)
        if (br_page_line(j->br, j->out))
            return 4;
    return j->err ? 4 : 0;
}

static int page_end(void *job)
{
    job_t *j = job;
    if (j->in_page) {
        br_page_end(j->br);
        j->in_page = false;
    }
    free_page(j);
    return j->err ? 4 : 0;
}

static int job_end(void *job)
{
    job_t *j = job;
    if (j->in_page)
        br_page_end(j->br);     // also after an error or cancel: ejects the partly printed page
    int rc = br_job_end(j->br); // EOJ + frees the encoder
    int err = j->err || rc;
    free_page(j);
    free(j);
    return err ? -1 : 0;
}

// --- test page: border, 16-step grey ramp, solid bar (as the PCL driver) ----

static int test_page(const printer_driver_t *d, const printer_io_t *io, int dpi, const char *label)
{
    (void)label;
    const printer_paper_t *pp = &d->papers[0];
    const double mm = dpi / 25.4;
    int w = (int)(pp->width / 100.0 * mm), h = (int)(pp->height / 100.0 * mm);
    void *job = job_begin(d, io, dpi, 0);
    if (!job)
        return -1;
    uint8_t *line = malloc((size_t)w);
    if (!line || page_begin(job, w, h, 1)) {
        free(line);
        job_end(job);
        return -1;
    }
    const int m = (int)(10 * mm), t = (int)(0.5 * mm);
    for (int y = 0; y < h; y++) {
        memset(line, 0xff, (size_t)w);
        if ((y >= m && y < m + t) || (y >= h - m - t && y < h - m))
            memset(line + m, 0, (size_t)(w - 2 * m));
        if (y >= m && y < h - m) {
            memset(line + m, 0, (size_t)t);
            memset(line + w - m - t, 0, (size_t)t);
        }
        if (y >= (int)(40 * mm) && y < (int)(55 * mm))
            for (int k = 0; k < 16; k++) {
                int x0 = 2 * m + (w - 4 * m) * k / 16, x1 = 2 * m + (w - 4 * m) * (k + 1) / 16;
                memset(line + x0, k * 17, (size_t)(x1 - x0));
            }
        if (y >= (int)(65 * mm) && y < (int)(70 * mm))
            memset(line + 2 * m, 0, (size_t)(w - 4 * m));
        if (page_line(job, y, line))
            break;
        if (io->progress && (y & 63) == 63)
            io->progress(io->ctx, y, h);
    }
    free(line);
    page_end(job);
    return job_end(job);
}

// Brother MFC-L2701D (also the DCP-L2500D / MFC-L2700 family: copy this entry with its USB ids)
const printer_driver_t brother_mfc_l2701d_driver = {
    .id = "brother-mfc-l2701d",
    .make_model = "Brother MFC-L2701D",
    .usb_mfg = "Brother",
    .usb_mdl = "MFC-L2701D",
    .usb_vid = 0x04f9,
    .usb_pid = 0x0373,
    .color = false,
    .scanner = false,
    .resolutions = {300},
    .nresolutions = 1,
    .papers = PAPERS,
    .npapers = (int)(sizeof(PAPERS) / sizeof(PAPERS[0])),
    .margin_left = 423,
    .margin_right = 423,
    .margin_top = 423,
    .margin_bottom = 423,
    .job_begin = job_begin,
    .page_begin = page_begin,
    .page_line = page_line,
    .page_end = page_end,
    .job_end = job_end,
    .test_page = test_page,
};
