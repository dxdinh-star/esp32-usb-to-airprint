// Bộ mã hóa raster cho máy in Brother (dòng DCP/MFC-L27xx...), port sang C từ brlaser
// (Copyright 2013 Peter De Wachter, GPL v2+). File này cũng theo giấy phép GPL v2+.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Trả 0 nếu OK. Gọi với data == NULL, len == 0 nghĩa là "flush".
typedef int (*br_sink_fn)(void *ctx, const uint8_t *data, size_t len);

typedef struct {
    int num_copies;          // >= 1
    int resolution;          // 300, 600 hoặc 1200
    bool duplex;
    bool economode;
    const char *sourcetray;  // "AUTO", "T1", "MP"...
    const char *mediatype;   // "REGULAR"...
    const char *papersize;   // "A4", "LETTER"...
} br_page_params_t;

typedef struct br_job br_job_t;

br_job_t *br_job_new(br_sink_fn sink, void *ctx, const char *job_name);
// line_bytes = số byte mỗi dòng, 1 bit/pixel, MSB = pixel trái nhất, bit 1 = đen
int br_page_begin(br_job_t *j, const br_page_params_t *p, int line_bytes);
int br_page_line(br_job_t *j, const uint8_t *line);
int br_page_end(br_job_t *j);
// Gửi EOJ, flush và giải phóng. Trả 0 nếu toàn bộ job ghi thành công.
int br_job_end(br_job_t *j);
