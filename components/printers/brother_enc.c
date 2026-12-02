// Port C của job.cc / line.cc / block.h trong brlaser. GPL v2+.
#include "brother_enc.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_EDITS 254
#define LINES_PER_BAND 64
#define MAX_BLOCK_SIZE 16350u
#define MAX_LINE_BYTES 4000

struct br_job {
    br_sink_fn sink;
    void *ctx;
    bool err;
    char name[80];
    int pages;

    bool have_params;
    int p_copies, p_res;
    bool p_duplex, p_eco;
    char p_tray[16], p_media[16], p_paper[16];

    int line_bytes, line_idx;
    uint8_t *ref, *enc, *blk;
    size_t enc_cap, blk_cap, blk_len;
    int blk_lines;
};

/* ---------- đầu ra ---------- */
static void emit(br_job_t *j, const void *d, size_t n)
{
    if (!j->err && n && j->sink(j->ctx, (const uint8_t *)d, n) != 0) {
        j->err = true;
    }
}

static void emitf(br_job_t *j, const char *fmt, ...)
{
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) emit(j, buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1);
}

/* ---------- nén một dòng (line.cc) ---------- */
static size_t put_overflow(int value, uint8_t *o)
{
    if (value < 0) return 0;
    if (value < 255) {
        o[0] = (uint8_t)value;
        return 1;
    }
    int k = value / 255;
    memset(o, 255, k);
    o[k] = (uint8_t)(value % 255);
    return (size_t)k + 1;
}

static size_t put_substitute(int offset, const uint8_t *src, int n, uint8_t *o)
{
    const int offset_max = 15, count_max = 7;
    int count = n - 1;
    int offset_low = offset < offset_max ? offset : offset_max;
    int count_low = count < count_max ? count : count_max;
    size_t w = 0;
    o[w++] = (uint8_t)((offset_low << 3) | count_low);
    w += put_overflow(offset - offset_max, o + w);
    w += put_overflow(count - count_max, o + w);
    memcpy(o + w, src, n);
    return w + n;
}

static size_t put_repeat(int offset, int count, uint8_t value, uint8_t *o)
{
    const int offset_max = 3, count_max = 31;
    count -= 2;
    int offset_low = offset < offset_max ? offset : offset_max;
    int count_low = count < count_max ? count : count_max;
    size_t w = 0;
    o[w++] = (uint8_t)(128 | (offset_low << 5) | count_low);
    w += put_overflow(offset - offset_max, o + w);
    w += put_overflow(count - count_max, o + w);
    o[w++] = value;
    return w;
}

static bool all_zeros(const uint8_t *b, int n)
{
    for (int i = 0; i < n; i++) if (b[i]) return false;
    return true;
}

static int repeat_length(const uint8_t *l, int p, int end)
{
    if (p == end) return 0;
    uint8_t k = l[p];
    int q = p + 1;
    while (q < end && l[q] == k) q++;
    return q - p;
}

static int substitute_length(const uint8_t *l, const uint8_t *r, int p, int end)
{
    if (p != end) {
        int it = p, next = p + 1, prev = p;
        while (next != end) {
            if (l[it] == r[it] && l[next] == r[next]) return it - p;
            if (l[it] == l[next] && l[it] == l[prev]) return prev - p;
            prev = it;
            it = next;
            next++;
        }
    }
    return end - p;
}

// Mã hóa so với dòng trước (reference). Kết quả trong j->enc.
static size_t encode_line_ref(br_job_t *j, const uint8_t *line)
{
    const uint8_t *ref = j->ref;
    int n = j->line_bytes;
    uint8_t *o = j->enc;
    if (all_zeros(line, n)) {
        o[0] = 0xFF;
        return 1;
    }
    size_t w = 0;
    o[w++] = 0;
    int num_edits = 0;
    int end = n;
    while (end > 0 && line[end - 1] == ref[end - 1]) end--;
    int p = 0;
    while (1) {
        int offset = 0;
        while (p < end && line[p] == ref[p]) { p++; offset++; }
        if (p == end) break;
        if (++num_edits == MAX_EDITS) {
            w += put_substitute(offset, line + p, end - p, o + w);
            break;
        }
        int s = substitute_length(line, ref, p, end);
        if (s > 0) {
            w += put_substitute(offset, line + p, s, o + w);
            p += s;
        } else {
            int r = repeat_length(line, p, end);
            w += put_repeat(offset, r, line[p], o + w);
            p += r;
        }
    }
    o[0] = (uint8_t)num_edits;
    return w;
}

// Mã hóa độc lập (không cần reference)
static size_t encode_line_solo(br_job_t *j, const uint8_t *line)
{
    int n = j->line_bytes;
    uint8_t *o = j->enc;
    if (all_zeros(line, n)) {
        o[0] = 0xFF;
        return 1;
    }
    o[0] = 1;
    return 1 + put_substitute(0, line, n, o + 1);
}

/* ---------- block (block.h) ---------- */
static void block_flush(br_job_t *j)
{
    if (j->blk_len == 0) return;
    char hdr[24];
    int n = snprintf(hdr, sizeof hdr, "%uw", (unsigned)(j->blk_len + 2));
    hdr[n++] = 0;
    hdr[n++] = (char)j->blk_lines;
    emit(j, hdr, n);
    emit(j, j->blk, j->blk_len);
    j->blk_len = 0;
    j->blk_lines = 0;
}

static void block_add(br_job_t *j, size_t n)
{
    memcpy(j->blk + j->blk_len, j->enc, n);
    j->blk_len += n;
    j->blk_lines++;
}

/* ---------- job (job.cc) ---------- */
br_job_t *br_job_new(br_sink_fn sink, void *ctx, const char *job_name)
{
    br_job_t *j = calloc(1, sizeof *j);
    if (!j) return NULL;
    j->sink = sink;
    j->ctx = ctx;
    strncpy(j->name, job_name ? job_name : "esp32", sizeof j->name - 1);
    for (char *c = j->name; *c; c++) {
        if ((unsigned char)*c < 32 || (unsigned char)*c >= 127 || *c == '"' || *c == '\\') *c = ' ';
    }
    return j;
}

static void begin_job(br_job_t *j)
{
    uint8_t zeros[128] = {0};
    emit(j, zeros, sizeof zeros);
    emitf(j, "\033%%-12345X@PJL\n");
    emitf(j, "@PJL JOB NAME=\"%s\"\n", j->name);
}

static void end_job(br_job_t *j)
{
    emitf(j, "\033%%-12345X@PJL\n");
    emitf(j, "@PJL EOJ NAME=\"%s\"\n", j->name);
    emitf(j, "\033%%-12345X\n");
}

static void write_page_header(br_job_t *j)
{
    emitf(j, "\033%%-12345X@PJL\n");
    if (j->p_res != 1200) {
        emitf(j, "@PJL SET RAS1200MODE = FALSE\n");
        emitf(j, "@PJL SET RESOLUTION = %d\n", j->p_res);
    } else {
        emitf(j, "@PJL SET RAS1200MODE = TRUE\n");
        emitf(j, "@PJL SET RESOLUTION = 600\n");
    }
    emitf(j, "@PJL SET ECONOMODE = %s\n", j->p_eco ? "ON" : "OFF");
    emitf(j, "@PJL SET SOURCETRAY = %s\n", j->p_tray);
    emitf(j, "@PJL SET MEDIATYPE = %s\n", j->p_media);
    emitf(j, "@PJL SET PAPER = %s\n", j->p_paper);
    emitf(j, "@PJL SET PAGEPROTECT = AUTO\n");
    emitf(j, "@PJL SET ORIENTATION = PORTRAIT\n");
    emitf(j, "@PJL ENTER LANGUAGE = PCL\n");
    emit(j, "\033E", 2);
    emitf(j, "\033&l%dX", j->p_copies > 1 ? j->p_copies : 1);
    if (j->p_duplex) emitf(j, "\033&l2S");
}

int br_page_begin(br_job_t *j, const br_page_params_t *p, int line_bytes)
{
    if (!j || j->err || line_bytes <= 0 || line_bytes > MAX_LINE_BYTES) return -1;

    if (j->pages == 0) begin_job(j);
    j->pages++;

    br_page_params_t q = *p;
    const char *tray = q.sourcetray ? q.sourcetray : "AUTO";
    const char *media = q.mediatype ? q.mediatype : "REGULAR";
    const char *paper = q.papersize ? q.papersize : "A4";
    if (!j->have_params || j->p_copies != q.num_copies || j->p_res != q.resolution ||
        j->p_duplex != q.duplex || j->p_eco != q.economode ||
        strcmp(j->p_tray, tray) || strcmp(j->p_media, media) || strcmp(j->p_paper, paper)) {
        j->have_params = true;
        j->p_copies = q.num_copies;
        j->p_res = q.resolution;
        j->p_duplex = q.duplex;
        j->p_eco = q.economode;
        snprintf(j->p_tray, sizeof j->p_tray, "%s", tray);
        snprintf(j->p_media, sizeof j->p_media, "%s", media);
        snprintf(j->p_paper, sizeof j->p_paper, "%s", paper);
        write_page_header(j);
    }

    if (j->line_bytes != line_bytes || !j->ref) {
        free(j->ref); free(j->enc); free(j->blk);
        j->line_bytes = line_bytes;
        // Trường hợp xấu nhất: 254 lệnh sửa, mỗi lệnh có vài byte overflow
        j->enc_cap = (size_t)line_bytes + MAX_EDITS * (6 + 2 * (line_bytes / 255 + 1)) + 32;
        j->blk_cap = MAX_BLOCK_SIZE + j->enc_cap;
        j->ref = calloc(1, line_bytes);
        j->enc = malloc(j->enc_cap);
        j->blk = malloc(j->blk_cap);
        if (!j->ref || !j->enc || !j->blk) {
            j->err = true;
            return -1;
        }
    }
    j->line_idx = 0;
    j->blk_len = 0;
    j->blk_lines = 0;
    emitf(j, "\033*b1030m");
    return j->err ? -1 : 0;
}

int br_page_line(br_job_t *j, const uint8_t *line)
{
    if (!j || j->err) return -1;
    size_t n;
    int i = j->line_idx;
    if (i == 0) {
        n = encode_line_solo(j, line);
    } else if (i % LINES_PER_BAND == 0) {
        block_flush(j);
        n = encode_line_solo(j, line);
    } else {
        n = encode_line_ref(j, line);
        if (!(j->blk_len + n < MAX_BLOCK_SIZE)) {
            block_flush(j);
            n = encode_line_solo(j, line);
        }
    }
    block_add(j, n);
    memcpy(j->ref, line, j->line_bytes);
    j->line_idx++;
    return j->err ? -1 : 0;
}

int br_page_end(br_job_t *j)
{
    if (!j || j->err) return -1;
    block_flush(j);
    emitf(j, "1030M\f");
    return j->err ? -1 : 0;
}

int br_job_end(br_job_t *j)
{
    if (!j) return -1;
    if (j->pages != 0) end_job(j);
    if (!j->err) j->sink(j->ctx, NULL, 0);   // flush
    int rc = j->err ? -1 : 0;
    free(j->ref); free(j->enc); free(j->blk);
    free(j);
    return rc;
}
