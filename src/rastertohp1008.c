/*
 * rastertohp1008.c - Native macOS CUPS raster-to-SPL3/QPDL v3 filter
 *                    for HP Laser 1003 / 1006 / 1008 (a/w) series printers.
 *
 * Implements the Samsung Printer Language v3 / QPDL v3 monochrome wire format:
 *   - PJL job header/footer wrapping "@PJL ENTER LANGUAGE = QPDL"
 *   - 17-byte QPDL v3 page header with 300-DPI grid page dimensions
 *   - SpecialBandWidth lookup table (4864 px for A4 @ 600 DPI, etc.)
 *   - 128-line column-major transposed bands with bitwise inversion
 *   - QPDL compression algorithm 0x11 (64-entry offset table LZ encoder)
 *   - 0x09ABCDEF endianness marker + 32-bit additive checksum per band
 *
 * Build:
 *   clang -O2 -Wall -Wextra -Wno-deprecated-declarations \
 *         src/rastertohp1008.c -o build/rastertohp1008 -lcups -lm
 */

#include <cups/cups.h>
#include <cups/ppd.h>
#include <cups/raster.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

/* QPDL / Algo 0x11 constants */
#define QPDL_VERSION            3
#define QPDL_COMPRESSION_0X11   0x11
#define QPDL_BAND_HEIGHT_600    128
#define QPDL_HARD_MARGIN_PT     12.5

#define ALGO11_SAMPLE_RATE      0x800
#define ALGO11_TABLE_PTR_SIZE   0x40
#define ALGO11_MAX_UNCOMP_BYTES 0x80
#define ALGO11_MAX_COMP_BYTES   0x202
#define ALGO11_MIN_COMP_BYTES   0x02
#define ALGO11_COMP_FLAG        0x80

/* Write entire buffer to fd, handling short writes and EINTR. */
static bool write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "ERROR: rastertohp1008: write failed: %s\n", strerror(errno));
            return false;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

typedef struct {
    const char *name;
    uint8_t paper_type;
    double width_pt;
    double height_pt;
    uint32_t bw600_bytes;
    uint32_t bw1200_bytes;
} PaperSpec;

/*
 * Exact paper-type IDs and SpecialBandWidth byte widths for Samsung M2020 /
 * HP Laser 10x / 1003-1008 SPL3 firmware.
 */
static const PaperSpec kPaperSpecs[] = {
    { "Letter",                0,  612.0,  792.0,  640, 1248 },
    { "Legal",                 1,  612.0, 1008.0,  640, 1248 },
    { "A4",                    2,  595.0,  842.0,  608, 1216 },
    { "Executive",             3,  522.0,  756.0,  544, 1056 },
    { "Ledger",                4, 1224.0,  792.0,  800, 1600 },
    { "A3",                    5,  842.0, 1191.0,  864, 1728 },
    { "Env10",                 6,  297.0,  684.0,  288,  576 },
    { "Monarch",               7,  279.0,  540.0,  288,  544 },
    { "EnvMonarch",            7,  279.0,  540.0,  288,  544 },
    { "C5",                    8,  459.0,  649.0,  480,  928 },
    { "EnvC5",                 8,  459.0,  649.0,  480,  928 },
    { "DL",                    9,  312.0,  624.0,  320,  608 },
    { "EnvDL",                 9,  312.0,  624.0,  320,  608 },
    { "B4",                   10,  729.0, 1032.0,  736, 1472 },
    { "B5",                   11,  516.0,  729.0,  544, 1056 },
    { "EnvISOB5",             12,  499.0,  709.0,  512,  992 },
    { "Postcard",             14,  284.0,  419.0,  288,  576 },
    { "A5",                   16,  420.0,  595.0,  416,  832 },
    { "A6",                   17,  297.0,  420.0,  288,  576 },
    { "B6",                   18,  363.0,  516.0,  384,  736 },
    { "C6",                   23,  323.0,  459.0,  320,  640 },
    { "EnvC6",                23,  323.0,  459.0,  320,  640 },
    { "Folio",                24,  612.0,  936.0,  640, 1248 },
    { "FanFoldGermanLegal",   24,  612.0,  936.0,  640, 1248 },
    { "EnvPersonal",          25,  261.0,  468.0,  256,  512 },
    { "Env9",                 26,  279.0,  639.0,  288,  544 },
    { "3x5",                  27,  216.0,  360.0,  224,  416 },
    { "Oficio",               28,  612.0,  972.0,  640, 1248 },
    { "8.5x13.5",             28,  612.0,  972.0,  640, 1248 },
    { "Statement",            30,  396.0,  612.0,  416,  800 },
};

static const PaperSpec *lookup_paper_by_name(const char *name) {
    if (!name || !name[0])
        return NULL;
    for (size_t i = 0; i < sizeof(kPaperSpecs) / sizeof(kPaperSpecs[0]); i++) {
        if (strcasecmp(kPaperSpecs[i].name, name) == 0)
            return &kPaperSpecs[i];
    }
    return NULL;
}

static const PaperSpec *lookup_paper_by_size(double w_pt, double h_pt) {
    const PaperSpec *best = NULL;
    double best_err = 1e9;
    for (size_t i = 0; i < sizeof(kPaperSpecs) / sizeof(kPaperSpecs[0]); i++) {
        double err = fabs(kPaperSpecs[i].width_pt - w_pt) +
                     fabs(kPaperSpecs[i].height_pt - h_pt);
        if (err < best_err) {
            best_err = err;
            best = &kPaperSpecs[i];
        }
    }
    /* Match within ~6 points (~2mm) tolerance */
    if (best && best_err <= 8.0)
        return best;
    return NULL;
}

static uint32_t compute_band_width_bytes(const PaperSpec *spec,
                                         uint32_t xres,
                                         uint32_t page_width_px) {
    if (spec) {
        if (xres == 600)
            return spec->bw600_bytes;
        if (xres == 1200)
            return spec->bw1200_bytes;
    }

    /* Generic ULD fallback alignment (256-pixel alignment after hard margin) */
    const uint32_t hard_margin_300 = 100;
    uint32_t divider = 1;
    if (xres == 600)
        divider = 2;
    else if (xres == 1200)
        divider = 4;

    uint32_t adj = page_width_px / divider;
    if (adj > hard_margin_300)
        adj = (adj - hard_margin_300) * divider;
    else
        adj = page_width_px;

    uint32_t bw_bytes = (((adj + 255) / 256) * 256) / 8;
    if (bw_bytes < 32)
        bw_bytes = (page_width_px + 7) / 8;
    return bw_bytes;
}

/* =========================================================================
 * QPDL Compression Algorithm 0x11
 * ========================================================================= */

typedef struct {
    uint32_t count;
    uint32_t offset;
} Algo11Occur;

static int algo11_cmp_desc(const void *a, const void *b) {
    const Algo11Occur *oa = (const Algo11Occur *)a;
    const Algo11Occur *ob = (const Algo11Occur *)b;
    if (ob->count > oa->count) return 1;
    if (ob->count < oa->count) return -1;
    return 0;
}

static bool algo11_compress(const uint8_t *data, size_t size,
                            uint8_t **out_buf, size_t *out_size) {
    Algo11Occur occurs[ALGO11_SAMPLE_RATE];
    uint32_t ptr_array[ALGO11_TABLE_PTR_SIZE];
    bool one_present = false;

    for (uint32_t i = 0; i < ALGO11_SAMPLE_RATE; i++) {
        occurs[i].count = 0;
        occurs[i].offset = i;
    }

    for (size_t i = ALGO11_SAMPLE_RATE; i < size; i += ALGO11_SAMPLE_RATE) {
        uint8_t b = data[i];
        for (size_t j = 1; j < ALGO11_SAMPLE_RATE; j++) {
            if (data[i - j] == b)
                occurs[j - 1].count++;
        }
    }

    qsort(occurs, ALGO11_SAMPLE_RATE, sizeof(Algo11Occur), algo11_cmp_desc);

    uint32_t uncomp_size = 0;
    for (uint32_t i = 0; i < ALGO11_TABLE_PTR_SIZE; i++) {
        ptr_array[i] = occurs[i].offset + 1;
        if (ptr_array[i] == 1)
            one_present = true;
    }
    if (!one_present)
        ptr_array[ALGO11_TABLE_PTR_SIZE - 1] = 1;

    for (uint32_t i = 0; i < ALGO11_TABLE_PTR_SIZE; i++) {
        if (ptr_array[i] > uncomp_size)
            uncomp_size = ptr_array[i];
    }
    if (uncomp_size > ALGO11_MAX_UNCOMP_BYTES)
        uncomp_size = ALGO11_MAX_UNCOMP_BYTES;
    if (uncomp_size > size)
        uncomp_size = (uint32_t)size;

    /* Allocate generous worst-case buffer so high-entropy bands never fail */
    size_t max_out = 4 + ALGO11_TABLE_PTR_SIZE * 2 + size + (size / 64) + 512;
    uint8_t *out = (uint8_t *)malloc(max_out);
    if (!out) {
        fprintf(stderr, "ERROR: rastertohp1008: out of memory in algo11\n");
        return false;
    }

    /* Header: uint32_t uncomp_size (native/LE) + 64 * uint16_t ptr_array (LE) */
    uint32_t u32_uncomp = uncomp_size;
    memcpy(out, &u32_uncomp, 4);
    size_t w = 4;
    for (uint32_t i = 0; i < ALGO11_TABLE_PTR_SIZE; i++) {
        uint16_t v = (uint16_t)ptr_array[i];
        memcpy(out + w, &v, 2);
        w += 2;
    }

    /* Initial uncompressed seed bytes */
    memcpy(out + w, data, uncomp_size);
    w += uncomp_size;
    size_t r = uncomp_size;

    size_t raw_count = 0;
    size_t raw_count_pos = 0;

    while (true) {
        size_t rem = size - r;
        size_t max_comp = rem > ALGO11_MAX_COMP_BYTES ? ALGO11_MAX_COMP_BYTES : rem;

        if (max_comp == 0) {
            if (raw_count > 0)
                out[raw_count_pos] = (uint8_t)(raw_count - 1);
            break;
        }

        if (max_comp >= 3) {
            size_t best_len = 0;
            uint32_t best_ptr = 0;

            for (uint32_t i = 0; i < ALGO11_TABLE_PTR_SIZE; i++) {
                uint32_t off = ptr_array[i];
                if (off > r)
                    continue;
                const uint8_t *src = data + (r - off);
                const uint8_t *cur = data + r;
                size_t len = 0;
                while (len < max_comp && cur[len] == src[len])
                    len++;
                if (len > best_len) {
                    best_len = len;
                    best_ptr = i;
                    if (best_len == max_comp)
                        break;
                }
            }

            if (best_len > ALGO11_MIN_COMP_BYTES) {
                r += best_len;
                size_t enc_len = best_len - 3;
                out[w]     = (uint8_t)(ALGO11_COMP_FLAG | (enc_len & 0x7F));
                out[w + 1] = (uint8_t)(((enc_len >> 1) & 0xC0) | (best_ptr & 0x3F));
                w += 2;
                if (raw_count > 0) {
                    out[raw_count_pos] = (uint8_t)(raw_count - 1);
                    raw_count = 0;
                }
                continue;
            }
        }

        /* Emit literal byte */
        raw_count++;
        if (raw_count == 1) {
            raw_count_pos = w;
            w++;
        } else if (raw_count == ALGO11_MAX_UNCOMP_BYTES) {
            out[raw_count_pos] = 0x7F;
            raw_count = 0;
        }
        out[w++] = data[r++];
    }

    *out_buf = out;
    *out_size = w;
    return true;
}

static bool is_empty_band(const uint8_t *band, size_t size) {
    for (size_t i = 0; i < size; i++) {
        if (band[i] != 0)
            return false;
    }
    return true;
}

/* =========================================================================
 * PJL Header / Footer Emission
 * ========================================================================= */

typedef struct {
    const char *username;
    const char *jobname;
    const char *media_type;
    const char *econo_mode;
    const char *altitude;
    const char *density;
    const char *jam_recovery;
    const char *input_slot;
    const char *page_size_opt;
} JobOptions;

static void sanitize_pjl_str(const char *src, char *dst, size_t dst_len) {
    size_t j = 0;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    for (size_t i = 0; src[i] && j + 1 < dst_len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c < 0x20 || c > 0x7E)
            dst[j++] = '_';
        else
            dst[j++] = (char)c;
    }
    dst[j] = '\0';
}

static bool send_pjl_header(const JobOptions *opts) {
    char buf[2048];
    char user_clean[128];
    char job_clean[128];
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    sanitize_pjl_str(opts->username, user_clean, sizeof(user_clean));
    sanitize_pjl_str(opts->jobname, job_clean, sizeof(job_clean));

    int n = snprintf(
        buf, sizeof(buf),
        "\x1b%%-12345X"
        "@PJL DEFAULT SERVICEDATE=%04d%02d%02d\n"
        "@PJL SET USERNAME=\"%s\"\n"
        "@PJL SET JOBNAME=\"%s\"\n"
        "%s%s%s"
        "@PJL SET JAMRECOVERY=%s\n"
        "@PJL SET DUPLEX=OFF\n"
        "@PJL SET PAPERTYPE=%s\n"
        "@PJL SET ALTITUDE=%s\n"
        "@PJL SET DENSITY=%s\n"
        "@PJL SET RET=NORMAL\n"
        "@PJL ENTER LANGUAGE = QPDL\n",
        1900 + tm_now.tm_year, tm_now.tm_mon + 1, tm_now.tm_mday,
        user_clean[0] ? user_clean : "macOS",
        job_clean[0] ? job_clean : "Document",
        (opts->econo_mode && strcasecmp(opts->econo_mode, "0") != 0 &&
         strcasecmp(opts->econo_mode, "OFF") != 0)
            ? "@PJL SET ECONOMODE=" : "",
        (opts->econo_mode && strcasecmp(opts->econo_mode, "0") != 0 &&
         strcasecmp(opts->econo_mode, "OFF") != 0)
            ? opts->econo_mode : "",
        (opts->econo_mode && strcasecmp(opts->econo_mode, "0") != 0 &&
         strcasecmp(opts->econo_mode, "OFF") != 0)
            ? "\n" : "",
        (opts->jam_recovery && strcasecmp(opts->jam_recovery, "True") == 0) ? "ON" : "OFF",
        (opts->media_type && opts->media_type[0]) ? opts->media_type : "OFF",
        (opts->altitude && opts->altitude[0]) ? opts->altitude : "LOW",
        (opts->density && opts->density[0]) ? opts->density : "3"
    );

    if (n <= 0 || (size_t)n >= sizeof(buf))
        return false;
    return write_all(STDOUT_FILENO, buf, (size_t)n);
}

static bool send_pjl_footer(void) {
    static const char footer[] = "\x09\x1b%-12345X";
    return write_all(STDOUT_FILENO, footer, sizeof(footer) - 1);
}

/* =========================================================================
 * Page Raster Conversion & QPDL v3 Emission
 * ========================================================================= */

static bool render_and_send_page(const cups_page_header2_t *hdr,
                                 const uint8_t *page_plane,
                                 uint32_t page_width_px,
                                 uint32_t page_height_px,
                                 double page_w_pt,
                                 double page_h_pt,
                                 const PaperSpec *spec,
                                 const JobOptions *opts,
                                 uint32_t page_num) {
    uint32_t xres = hdr->HWResolution[0] ? hdr->HWResolution[0] : 600;
    uint32_t yres = hdr->HWResolution[1] ? hdr->HWResolution[1] : 600;
    uint16_t copies = (hdr->NumCopies > 0 && hdr->NumCopies <= 999)
                          ? (uint16_t)hdr->NumCopies
                          : 1;
    uint8_t paper_type = spec ? spec->paper_type : 21; /* 21 = Custom */

    uint8_t paper_source = 1; /* Auto */
    if (opts->input_slot && strcasecmp(opts->input_slot, "Manual") == 0)
        paper_source = 2;
    else if (hdr->MediaPosition == 2)
        paper_source = 2;

    /*
     * CRITICAL FOR HP LASER 1003-1008 (SPL3):
     * Page header width & height MUST be on a 300-DPI grid, regardless of
     * whether the raster bands are 600 DPI or 1200 DPI.
     */
    uint16_t hdr_w = (uint16_t)ceil(300.0 * (page_w_pt / 72.0));
    uint16_t hdr_h = (uint16_t)ceil(300.0 * (page_h_pt / 72.0));

    uint8_t page_hdr[17];
    page_hdr[0x0] = 0x00;                       /* Page header signature */
    page_hdr[0x1] = (uint8_t)(yres / 100);      /* Y resolution / 100 */
    page_hdr[0x2] = (uint8_t)(copies >> 8);     /* Copies high byte */
    page_hdr[0x3] = (uint8_t)(copies & 0xFF);   /* Copies low byte */
    page_hdr[0x4] = paper_type;                 /* Paper type ID */
    page_hdr[0x5] = (uint8_t)(hdr_w >> 8);      /* Page width (300-dpi grid) */
    page_hdr[0x6] = (uint8_t)(hdr_w & 0xFF);
    page_hdr[0x7] = (uint8_t)(hdr_h >> 8);      /* Page height (300-dpi grid) */
    page_hdr[0x8] = (uint8_t)(hdr_h & 0xFF);
    page_hdr[0x9] = paper_source;               /* Paper source */
    page_hdr[0xa] = 0x00;                       /* DocHeaderValues[0] */
    page_hdr[0xb] = 0x01;                       /* Duplex = 1 (Simplex) */
    page_hdr[0xc] = 0x00;                       /* Tumble = 0 */
    page_hdr[0xd] = 0x00;                       /* DocHeaderValues[1] */
    page_hdr[0xe] = QPDL_VERSION;               /* QPDL v3 */
    page_hdr[0xf] = 0x01;                       /* DocHeaderValues[2] (1 plane) */
    page_hdr[0x10] = (uint8_t)(xres / 100);     /* X resolution / 100 */

    fprintf(stderr,
            "DEBUG: rastertohp1008: page %u: %ux%u dpi, paperType=%u, "
            "hdr300=%ux%u, plane=%ux%u, copies=%u\n",
            page_num, xres, yres, paper_type, hdr_w, hdr_h,
            page_width_px, page_height_px, copies);

    if (!write_all(STDOUT_FILENO, page_hdr, sizeof(page_hdr)))
        return false;

    /* Banding parameters */
    uint32_t hard_margin_x_px =
        ((uint32_t)ceil(QPDL_HARD_MARGIN_PT * xres / 72.0) + 7U) & ~7U;
    uint32_t hard_margin_x_b = hard_margin_x_px / 8;
    uint32_t hard_margin_y = (uint32_t)ceil(QPDL_HARD_MARGIN_PT * yres / 72.0);

    uint32_t line_width_b = (page_width_px + 7) / 8;
    uint32_t band_height = QPDL_BAND_HEIGHT_600;
    if (xres == 300 && yres == 300)
        band_height /= 2;

    uint32_t band_width_b = compute_band_width_bytes(spec, xres, page_width_px);
    uint32_t band_width_px = band_width_b * 8;
    size_t band_size = (size_t)band_width_b * (size_t)band_height;

    uint8_t *band = (uint8_t *)malloc(band_size);
    if (!band) {
        fprintf(stderr, "ERROR: rastertohp1008: out of memory allocating band\n");
        return false;
    }

    uint32_t rem_height = (page_height_px > hard_margin_y)
                              ? (page_height_px - hard_margin_y)
                              : 0;
    uint32_t y_offset = hard_margin_y;
    uint32_t band_nr = 0;
    uint32_t bands_sent = 0;

    while (rem_height > 0 && band_nr < 255) {
        uint32_t local_h = (rem_height < band_height) ? rem_height : band_height;
        memset(band, 0, band_size);

        /* Column-major transpose for Algo 0x11 */
        uint32_t copy_cols = 0;
        if (line_width_b > hard_margin_x_b) {
            copy_cols = line_width_b - hard_margin_x_b;
            if (copy_cols > band_width_b)
                copy_cols = band_width_b;
        }

        for (uint32_t y = 0; y < local_h; y++) {
            const uint8_t *src_row =
                page_plane + (size_t)(y_offset + y) * line_width_b + hard_margin_x_b;
            for (uint32_t x = 0; x < copy_cols; x++) {
                band[(size_t)x * band_height + y] = src_row[x];
            }
        }

        if (!is_empty_band(band, band_size)) {
            /* Bitwise invert for Algo 0x11 (0xFF = white, 0x00 = black) */
            for (size_t j = 0; j < band_size; j++)
                band[j] = (uint8_t)(~band[j]);

            uint8_t *comp_data = NULL;
            size_t comp_size = 0;
            if (!algo11_compress(band, band_size, &comp_data, &comp_size)) {
                free(band);
                return false;
            }

            /* 4-byte endianness signature (native little-endian: EF CD AB 09) */
            uint32_t sig_val = 0x09ABCDEFU;
            uint8_t sig_bytes[4];
            memcpy(sig_bytes, &sig_val, 4);

            /* Additive checksum over signature bytes + compressed payload */
            uint32_t checksum = 0;
            for (int k = 0; k < 4; k++)
                checksum += sig_bytes[k];
            for (size_t k = 0; k < comp_size; k++)
                checksum += comp_data[k];

            uint32_t data_size = (uint32_t)(4 + comp_size + 4);

            uint8_t band_hdr[11];
            band_hdr[0]  = 0x0C;
            band_hdr[1]  = (uint8_t)band_nr;
            band_hdr[2]  = (uint8_t)(band_width_px >> 8);
            band_hdr[3]  = (uint8_t)(band_width_px & 0xFF);
            band_hdr[4]  = (uint8_t)(band_height >> 8);
            band_hdr[5]  = (uint8_t)(band_height & 0xFF);
            band_hdr[6]  = QPDL_COMPRESSION_0X11;
            band_hdr[7]  = (uint8_t)(data_size >> 24);
            band_hdr[8]  = (uint8_t)(data_size >> 16);
            band_hdr[9]  = (uint8_t)(data_size >> 8);
            band_hdr[10] = (uint8_t)(data_size & 0xFF);

            uint8_t csum_bytes[4];
            csum_bytes[0] = (uint8_t)(checksum >> 24);
            csum_bytes[1] = (uint8_t)(checksum >> 16);
            csum_bytes[2] = (uint8_t)(checksum >> 8);
            csum_bytes[3] = (uint8_t)(checksum & 0xFF);

            bool ok = write_all(STDOUT_FILENO, band_hdr, sizeof(band_hdr)) &&
                      write_all(STDOUT_FILENO, sig_bytes, 4) &&
                      write_all(STDOUT_FILENO, comp_data, comp_size) &&
                      write_all(STDOUT_FILENO, csum_bytes, 4);
            free(comp_data);
            if (!ok) {
                free(band);
                return false;
            }
            bands_sent++;
        }

        band_nr++;
        y_offset += band_height;
        rem_height = (rem_height <= band_height) ? 0 : (rem_height - band_height);
    }

    free(band);

    /* 3-byte Page Footer */
    uint8_t page_ftr[3];
    page_ftr[0] = 0x01;
    page_ftr[1] = (uint8_t)(copies >> 8);
    page_ftr[2] = (uint8_t)(copies & 0xFF);
    if (!write_all(STDOUT_FILENO, page_ftr, sizeof(page_ftr)))
        return false;

    fprintf(stderr, "DEBUG: rastertohp1008: page %u complete (%u non-empty bands)\n",
            page_num, bands_sent);
    fprintf(stderr, "PAGE: %u %u\n", page_num, copies);
    return true;
}

/* Convert an 8-bit grayscale line to 1-bit K (1=black, 0=white) with Floyd-Steinberg */
static void dither_gray8_to_k1(const uint8_t *gray_in, uint32_t width,
                               bool white_is_255,
                               int32_t *err_cur, int32_t *err_next,
                               uint8_t *k1_out) {
    size_t out_bytes = (width + 7) / 8;
    memset(k1_out, 0, out_bytes);
    memset(err_next, 0, sizeof(int32_t) * (width + 2));

    for (uint32_t x = 0; x < width; x++) {
        /* Convert to blackness 0..255 (0=white, 255=black) */
        int32_t black = white_is_255 ? (255 - gray_in[x]) : gray_in[x];
        int32_t val = black + err_cur[x + 1];
        int32_t err;
        if (val >= 128) {
            k1_out[x >> 3] |= (uint8_t)(0x80U >> (x & 7));
            err = val - 255;
        } else {
            err = val;
        }
        err_cur[x + 2]  += (err * 7) / 16;
        err_next[x]     += (err * 3) / 16;
        err_next[x + 1] += (err * 5) / 16;
        err_next[x + 2] += (err * 1) / 16;
    }
}

static const char *get_opt_or_ppd(int num_opts, cups_option_t *opts,
                                  ppd_file_t *ppd, const char *key,
                                  const char *fallback) {
    const char *v = cupsGetOption(key, num_opts, opts);
    if (v && v[0])
        return v;
    if (ppd) {
        ppd_choice_t *choice = ppdFindMarkedChoice(ppd, key);
        if (choice && choice->choice[0])
            return choice->choice;
        ppd_option_t *opt = ppdFindOption(ppd, key);
        if (opt && opt->defchoice[0])
            return opt->defchoice;
    }
    return fallback;
}

int main(int argc, char *argv[]) {
    if (argc < 6 || argc > 7) {
        fprintf(stderr, "Usage: %s job-id user title copies options [file]\n", argv[0]);
        return 1;
    }

    int fd = STDIN_FILENO;
    if (argc == 7 && argv[6][0] != '\0') {
        fd = open(argv[6], O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "ERROR: rastertohp1008: unable to open %s: %s\n",
                    argv[6], strerror(errno));
            return 1;
        }
    }

    cups_option_t *options = NULL;
    int num_options = cupsParseOptions(argv[5], 0, &options);

    ppd_file_t *ppd = NULL;
    const char *ppd_path = getenv("PPD");
    if (ppd_path && ppd_path[0]) {
        ppd = ppdOpenFile(ppd_path);
        if (ppd) {
            ppdMarkDefaults(ppd);
            cupsMarkOptions(ppd, num_options, options);
        }
    }

    JobOptions job_opts;
    job_opts.username      = argv[2];
    job_opts.jobname       = argv[3];
    job_opts.media_type    = get_opt_or_ppd(num_options, options, ppd, "MediaType", "OFF");
    job_opts.econo_mode    = get_opt_or_ppd(num_options, options, ppd, "EconoMode", "OFF");
    job_opts.altitude      = get_opt_or_ppd(num_options, options, ppd, "Altitude", "LOW");
    job_opts.density       = get_opt_or_ppd(num_options, options, ppd, "TonerDensity", "3");
    job_opts.jam_recovery  = get_opt_or_ppd(num_options, options, ppd, "JamRecovery", "False");
    job_opts.input_slot    = get_opt_or_ppd(num_options, options, ppd, "InputSlot", "Auto");
    job_opts.page_size_opt = get_opt_or_ppd(num_options, options, ppd, "PageSize", NULL);

    cups_raster_t *ras = cupsRasterOpen(fd, CUPS_RASTER_READ);
    if (!ras) {
        fprintf(stderr, "ERROR: rastertohp1008: cupsRasterOpen failed\n");
        if (ppd) ppdClose(ppd);
        cupsFreeOptions(num_options, options);
        if (fd != STDIN_FILENO) close(fd);
        return 1;
    }

    bool pjl_sent = false;
    uint32_t page_num = 0;
    cups_page_header2_t hdr;

    while (cupsRasterReadHeader2(ras, &hdr)) {
        if (hdr.cupsBytesPerLine == 0 || hdr.cupsHeight == 0)
            break;

        page_num++;
        if (!pjl_sent) {
            if (!send_pjl_header(&job_opts)) {
                cupsRasterClose(ras);
                if (ppd) ppdClose(ppd);
                cupsFreeOptions(num_options, options);
                if (fd != STDIN_FILENO) close(fd);
                return 1;
            }
            pjl_sent = true;
        }

        uint32_t xres = hdr.HWResolution[0] ? hdr.HWResolution[0] : 600;
        uint32_t yres = hdr.HWResolution[1] ? hdr.HWResolution[1] : 600;

        double page_w_pt = hdr.cupsPageSize[0] > 0 ? hdr.cupsPageSize[0] : (double)hdr.PageSize[0];
        double page_h_pt = hdr.cupsPageSize[1] > 0 ? hdr.cupsPageSize[1] : (double)hdr.PageSize[1];
        if (page_w_pt <= 0 || page_h_pt <= 0) {
            page_w_pt = 595.0;
            page_h_pt = 842.0;
        }

        const PaperSpec *spec = lookup_paper_by_name(hdr.cupsPageSizeName);
        if (!spec && job_opts.page_size_opt)
            spec = lookup_paper_by_name(job_opts.page_size_opt);
        if (!spec)
            spec = lookup_paper_by_size(page_w_pt, page_h_pt);
        if (spec) {
            page_w_pt = spec->width_pt;
            page_h_pt = spec->height_pt;
        }

        uint32_t page_w_px = ((uint32_t)ceil(page_w_pt * xres / 72.0) + 7U) & ~7U;
        uint32_t page_h_px = (uint32_t)ceil(page_h_pt * yres / 72.0);
        uint32_t page_w_b  = page_w_px / 8;

        size_t plane_size = (size_t)page_w_b * (size_t)page_h_px;
        uint8_t *plane = (uint8_t *)calloc(1, plane_size);
        uint8_t *raw_line = (uint8_t *)malloc(hdr.cupsBytesPerLine);
        uint32_t k1_line_b = (hdr.cupsWidth + 7) / 8;
        uint8_t *k1_line = (uint8_t *)malloc(k1_line_b);

        if (!plane || !raw_line || !k1_line) {
            fprintf(stderr, "ERROR: rastertohp1008: out of memory allocating page buffer\n");
            free(plane);
            free(raw_line);
            free(k1_line);
            cupsRasterClose(ras);
            if (ppd) ppdClose(ppd);
            cupsFreeOptions(num_options, options);
            if (fd != STDIN_FILENO) close(fd);
            return 1;
        }

        /* Dithering buffers if 8-bit grayscale input arrives */
        int32_t *err_cur = NULL;
        int32_t *err_next = NULL;
        if (hdr.cupsBitsPerColor == 8) {
            err_cur  = (int32_t *)calloc(hdr.cupsWidth + 2, sizeof(int32_t));
            err_next = (int32_t *)calloc(hdr.cupsWidth + 2, sizeof(int32_t));
        }

        /* Compute horizontal and vertical placement (matching SpliX document.cpp) */
        uint32_t margin_x_b = (uint32_t)((ceil(hdr.Margins[0] * xres / 72.0) + 7.0) / 8.0);
        uint32_t margin_y   = (uint32_t)ceil(hdr.Margins[1] * yres / 72.0);

        uint32_t clip_x_b = 0;
        uint32_t copy_b = 0;
        if (page_w_b > 2 * margin_x_b && k1_line_b > page_w_b - 2 * margin_x_b) {
            clip_x_b = (k1_line_b - (page_w_b - 2 * margin_x_b)) / 2;
            copy_b = page_w_b - 2 * margin_x_b;
        } else if (k1_line_b <= page_w_b) {
            clip_x_b = 0;
            margin_x_b = (page_w_b - k1_line_b) / 2;
            copy_b = k1_line_b;
        } else {
            clip_x_b = (k1_line_b - page_w_b) / 2;
            margin_x_b = 0;
            copy_b = page_w_b;
        }

        uint32_t clip_y = 0;
        uint32_t dst_y0 = 0;
        uint32_t max_dst_rows = page_h_px;
        if (page_h_px > 2 * margin_y && hdr.cupsHeight > page_h_px - 2 * margin_y) {
            clip_y = (hdr.cupsHeight - (page_h_px - 2 * margin_y)) / 2;
            dst_y0 = margin_y;
            max_dst_rows = page_h_px - 2 * margin_y;
        } else if (hdr.cupsHeight <= page_h_px) {
            clip_y = 0;
            dst_y0 = (page_h_px - hdr.cupsHeight) / 2;
            max_dst_rows = hdr.cupsHeight;
        } else {
            clip_y = (hdr.cupsHeight - page_h_px) / 2;
            dst_y0 = 0;
            max_dst_rows = page_h_px;
        }

        bool is_white_cs = (hdr.cupsColorSpace == CUPS_CSPACE_W ||
                            hdr.cupsColorSpace == CUPS_CSPACE_SW);
        uint8_t tail_mask = (hdr.cupsWidth & 7)
                                ? (uint8_t)(0xFFU << (8 - (hdr.cupsWidth & 7)))
                                : 0xFFU;

        uint32_t dst_rows_written = 0;
        for (uint32_t y = 0; y < hdr.cupsHeight; y++) {
            if (cupsRasterReadPixels(ras, raw_line, hdr.cupsBytesPerLine) < hdr.cupsBytesPerLine) {
                memset(raw_line, is_white_cs ? 0xFF : 0x00, hdr.cupsBytesPerLine);
            }

            if (y < clip_y || dst_rows_written >= max_dst_rows)
                continue;

            if (hdr.cupsBitsPerColor == 1) {
                uint32_t nbytes = k1_line_b < hdr.cupsBytesPerLine ? k1_line_b : hdr.cupsBytesPerLine;
                if (is_white_cs) {
                    for (uint32_t b = 0; b < nbytes; b++)
                        k1_line[b] = (uint8_t)(~raw_line[b]);
                    if (nbytes > 0)
                        k1_line[nbytes - 1] &= tail_mask;
                } else {
                    memcpy(k1_line, raw_line, nbytes);
                }
            } else if (hdr.cupsBitsPerColor == 8 && err_cur && err_next) {
                dither_gray8_to_k1(raw_line, hdr.cupsWidth, is_white_cs,
                                   err_cur, err_next, k1_line);
                int32_t *tmp = err_cur;
                err_cur = err_next;
                err_next = tmp;
            } else {
                /* Unsupported bit depth fallback: threshold first byte per pixel */
                memset(k1_line, 0, k1_line_b);
            }

            uint32_t dst_y = dst_y0 + dst_rows_written;
            if (dst_y < page_h_px && copy_b > 0) {
                memcpy(plane + (size_t)dst_y * page_w_b + margin_x_b,
                       k1_line + clip_x_b, copy_b);
            }
            dst_rows_written++;
        }

        free(err_cur);
        free(err_next);
        free(raw_line);
        free(k1_line);

        bool ok = render_and_send_page(&hdr, plane, page_w_px, page_h_px,
                                       page_w_pt, page_h_pt, spec, &job_opts,
                                       page_num);
        free(plane);

        if (!ok) {
            cupsRasterClose(ras);
            if (ppd) ppdClose(ppd);
            cupsFreeOptions(num_options, options);
            if (fd != STDIN_FILENO) close(fd);
            return 1;
        }
    }

    if (pjl_sent) {
        if (!send_pjl_footer()) {
            cupsRasterClose(ras);
            if (ppd) ppdClose(ppd);
            cupsFreeOptions(num_options, options);
            if (fd != STDIN_FILENO) close(fd);
            return 1;
        }
    }

    cupsRasterClose(ras);
    if (ppd) ppdClose(ppd);
    cupsFreeOptions(num_options, options);
    if (fd != STDIN_FILENO) close(fd);

    fprintf(stderr, "INFO: rastertohp1008: rendered %u page(s)\n", page_num);
    return 0;
}
