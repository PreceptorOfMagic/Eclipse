#include "coop_join.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* How far beyond its edge a pane's prediction is kept exact: multiples of every CTB size, the widest that keeps the
 * picture within what a 4K decoder takes. x265 searches 80 lines out, and 64 was measured to be too few; a block that
 * inherits a fast neighbour's motion lands further out still, seen past 128 and never past 192. */
static const unsigned gaps[] = {256, 192, 128};
#define PICTURE_MAX 8912896u
#define WIDTH_MAX 4096u
#define MAX_SLICES 64
#define MAX_RPS 65
#define MAX_REFS 16
#define HEADER_BYTES 1024
#define POC_BITS 16
#define POC_SPAN 30000

/* ---------------------------------------------------------------------------------- reading and writing bits ---- */

typedef struct {
    const unsigned char *p;
    size_t bits, at;
    bool bad;
} reader_t;

static unsigned rd(reader_t *r, unsigned n) {
    unsigned v = 0;
    if (r->at + n > r->bits) {
        r->bad = true;
        return 0;
    }
    while (n-- > 0) {
        v = v << 1 | (r->p[r->at >> 3] >> (7 - (r->at & 7)) & 1u);
        r->at++;
    }
    return v;
}

static unsigned rd_ue(reader_t *r) {
    unsigned zeros = 0;
    while (!r->bad && rd(r, 1) == 0) {
        if (++zeros > 31) {
            r->bad = true;
        }
    }
    return r->bad ? 0 : (1u << zeros) - 1 + (zeros > 0 ? rd(r, zeros) : 0);
}

static int rd_se(reader_t *r) {
    const unsigned k = rd_ue(r);
    return (k & 1) != 0 ? (int) ((k + 1) / 2) : -(int) (k / 2);
}

/* Unsigned with a limit, for every value that is used as a count or a shift. */
static unsigned rd_max(reader_t *r, unsigned max) {
    const unsigned v = rd_ue(r);
    if (v > max) {
        r->bad = true;
        return 0;
    }
    return v;
}

typedef struct {
    unsigned char p[HEADER_BYTES];
    size_t bits;
} writer_t;

static void wr(writer_t *w, unsigned v, unsigned n) {
    while (n-- > 0 && w->bits < sizeof(w->p) * 8) {
        const size_t at = w->bits++;
        if ((at & 7) == 0) {
            w->p[at >> 3] = 0;
        }
        w->p[at >> 3] |= (unsigned char) ((v >> n & 1u) << (7 - (at & 7)));
    }
}

static void wr_ue(writer_t *w, unsigned v) {
    unsigned n = 0;
    while ((v + 1) >> (n + 1) != 0) {
        n++;
    }
    wr(w, 0, n);
    wr(w, v + 1, n + 1);
}

static void wr_se(writer_t *w, int v) {
    wr_ue(w, v > 0 ? (unsigned) (2 * v - 1) : (unsigned) (-2 * v));
}

static void wr_align(writer_t *w) {
    wr(w, 1, 1);
    while ((w->bits & 7) != 0) {
        wr(w, 0, 1);
    }
}

static unsigned bits_for(unsigned count) {
    unsigned n = 0;
    while (count > 1u << n) {
        n++;
    }
    return n;
}

/* ------------------------------------------------------------------------------------------ parameter sets ---- */

typedef struct {
    unsigned n;
    int delta[MAX_REFS];
    bool used[MAX_REFS];
    unsigned negative;
} rps_t;

typedef struct {
    unsigned char ptl[11];
    unsigned width, height, crop_right, crop_bottom;
    unsigned depth_y, depth_c, poc_bits;
    unsigned block[6]; /* minCb-3, diffCb, minTb-2, diffTb, transform depth inter, intra */
    bool amp, sao, long_term, tmvp, strong_intra;
    unsigned rps_count, lt_count;
    rps_t rps[MAX_RPS];
    unsigned char vui[24]; /* aspect ratio to chroma position, as coded */
    unsigned vui_bits;
} sps_t;

typedef struct {
    bool dependent, output, sign_hiding, cabac_init, constrained_intra, transform_skip, cu_qp_delta, slice_chroma_qp,
            weighted, bypass, across_slices, deblock_override, deblock_off, lists, extension;
    unsigned extra, refs, cu_qp_depth, merge_level;
    int qp, cb, cr, beta, tc;
} pps_t;

typedef struct {
    int type; /* 1 P, 2 I */
    unsigned address, poc;
    int ref_delta;
    bool tmvp, sao_y, sao_c, cabac_init, deblock_off, across;
    unsigned weight_at, weight_bits; /* in the header it was read from */
    unsigned char weights[80];
    unsigned merge;
    int qp_delta, cb, cr, beta, tc;
    const unsigned char *data;
    size_t len;
} slice_t;

typedef struct {
    bool have_sps, have_pps, alive, pending, intra;
    sps_t sps;
    pps_t pps;
    slice_t slice[MAX_SLICES];
    unsigned slices;
    unsigned last_poc;  /* in the stream's own count */
    int reference;      /* our count: the R' that holds this pane's newest picture, -1 for none */
} pane_t;

typedef struct {
    uint8_t skip, depth, intra, ref, mode;
    int x, y;
} unit_t;

typedef struct {
    unsigned char *p;
    size_t len;
    uint32_t key;
} payload_t;

#define PAYLOADS 24

struct coop_join_t {
    bool columns, started;
    pane_t pane[2];
    pps_t pps; /* of the pictures that carry panes */
    unsigned gap, width, height, pane_w, pane_h, ctb, ctb_log, min_log, cols, rows;
    int poc;
    const char *reason;
    unit_t *units;
    payload_t payload[PAYLOADS];
    unsigned payloads;
};

static size_t unescape(const unsigned char *in, size_t len, unsigned char *out, size_t cap, uint16_t *from) {
    size_t n = 0;
    unsigned zeros = 0;
    for (size_t i = 0; i < len && n < cap; ++i) {
        if (zeros >= 2 && in[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = in[i] == 0 ? zeros + 1 : 0;
        if (from != NULL) {
            from[n] = (uint16_t) i;
        }
        out[n++] = in[i];
    }
    return n;
}

static void read_rps(reader_t *r, unsigned index, const sps_t *sps, rps_t *out) {
    memset(out, 0, sizeof(*out));
    if (index > 0 && rd(r, 1)) {
        const unsigned back = index == sps->rps_count ? rd_max(r, index - 1) + 1 : 1;
        const bool minus = rd(r, 1);
        const int delta = (int) (rd_max(r, 32767) + 1) * (minus ? -1 : 1);
        const rps_t *from = &sps->rps[index - back];
        bool used[MAX_REFS + 1] = {false}, keep[MAX_REFS + 1];
        for (unsigned j = 0; j <= from->n && j <= MAX_REFS; ++j) {
            used[j] = rd(r, 1);
            keep[j] = used[j] || rd(r, 1);
        }
        /* The order the standard gives: nearest first, the earlier pictures and then the later ones. */
        for (int later = 0; later < 2; ++later) {
            for (unsigned k = 0; k <= from->n; ++k) {
                /* walk the source outwards from the present on this side */
                int best = 0;
                unsigned pick = MAX_REFS + 1;
                for (unsigned j = 0; j <= from->n && j <= MAX_REFS; ++j) {
                    const int d = delta + (j < from->n ? from->delta[j] : 0);
                    bool done = !keep[j] || (later ? d <= 0 : d >= 0);
                    for (unsigned m = 0; m < out->n && !done; ++m) {
                        done = out->delta[m] == d;
                    }
                    if (!done && (pick > MAX_REFS || (later ? d < best : d > best))) {
                        best = d;
                        pick = j;
                    }
                }
                if (pick > MAX_REFS || out->n >= MAX_REFS) {
                    break;
                }
                out->delta[out->n] = best;
                out->used[out->n++] = used[pick];
            }
            if (!later) {
                out->negative = out->n;
            }
        }
        return;
    }
    const unsigned before = rd_max(r, MAX_REFS), after = rd_max(r, MAX_REFS);
    if (before + after > MAX_REFS) {
        r->bad = true;
        return;
    }
    int d = 0;
    for (unsigned i = 0; i < before; ++i) {
        d -= (int) rd_max(r, 32767) + 1;
        out->delta[out->n] = d;
        out->used[out->n++] = rd(r, 1);
    }
    out->negative = before;
    d = 0;
    for (unsigned i = 0; i < after; ++i) {
        d += (int) rd_max(r, 32767) + 1;
        out->delta[out->n] = d;
        out->used[out->n++] = rd(r, 1);
    }
}

static const char *read_sps(reader_t *r, sps_t *s) {
    memset(s, 0, sizeof(*s));
    rd(r, 4);
    if (rd(r, 3) != 0) {
        return "temporal layers";
    }
    rd(r, 1);
    for (unsigned i = 0; i < 11; ++i) {
        s->ptl[i] = (unsigned char) rd(r, 8);
    }
    rd(r, 8);
    rd_ue(r);
    if (rd_ue(r) != 1) {
        return "a chroma format other than 4:2:0";
    }
    s->width = rd_max(r, 8192);
    s->height = rd_max(r, 8192);
    if (rd(r, 1)) {
        const unsigned left = rd_ue(r);
        s->crop_right = 2 * rd_max(r, 512);
        const unsigned top = rd_ue(r);
        s->crop_bottom = 2 * rd_max(r, 512);
        if (left != 0 || top != 0) {
            return "a crop at the top or left";
        }
    }
    s->depth_y = rd_max(r, 8);
    s->depth_c = rd_max(r, 8);
    s->poc_bits = rd_max(r, 12) + 4;
    rd(r, 1);
    for (int i = 0; i < 3; ++i) {
        rd_ue(r);
    }
    for (int i = 0; i < 6; ++i) {
        s->block[i] = rd_max(r, 4);
    }
    if (rd(r, 1)) {
        return "scaling lists";
    }
    s->amp = rd(r, 1);
    s->sao = rd(r, 1);
    if (rd(r, 1)) {
        return "PCM blocks";
    }
    const unsigned sets = rd_max(r, MAX_RPS - 1);
    for (unsigned i = 0; i < sets && !r->bad; ++i) {
        s->rps_count = sets; /* a set in the SPS never carries the distance a slice's does */
        const unsigned index = i;
        if (index == sets) {
            break;
        }
        read_rps(r, index, s, &s->rps[index]);
    }
    s->long_term = rd(r, 1);
    if (s->long_term) {
        s->lt_count = rd_max(r, 32);
        for (unsigned i = 0; i < s->lt_count; ++i) {
            rd(r, s->poc_bits);
            rd(r, 1);
        }
    }
    s->tmvp = rd(r, 1);
    s->strong_intra = rd(r, 1);
    if (rd(r, 1)) {
        const size_t start = r->at;
        if (rd(r, 1) && rd(r, 8) == 255) {
            rd(r, 32);
        }
        if (rd(r, 1)) {
            rd(r, 1);
        }
        if (rd(r, 1)) {
            rd(r, 4);
            if (rd(r, 1)) {
                rd(r, 24);
            }
        }
        if (rd(r, 1)) {
            rd_ue(r);
            rd_ue(r);
        }
        const size_t end = r->at;
        if (!r->bad && end - start <= sizeof(s->vui) * 8) {
            reader_t v = *r;
            v.at = start;
            s->vui_bits = (unsigned) (end - start);
            for (unsigned i = 0; i < s->vui_bits; ++i) {
                s->vui[i >> 3] |= (unsigned char) (rd(&v, 1) << (7 - (i & 7)));
            }
        }
    }
    const unsigned ctb_log = s->block[0] + 3 + s->block[1];
    if (r->bad || s->width == 0 || s->height == 0 || ctb_log < 4 || ctb_log > 6) {
        return "a malformed sequence header";
    }
    return NULL;
}

static const char *read_pps(reader_t *r, pps_t *p) {
    memset(p, 0, sizeof(*p));
    if (rd_ue(r) != 0 || rd_ue(r) != 0) {
        return "more than one set of parameters";
    }
    p->dependent = rd(r, 1);
    p->output = rd(r, 1);
    p->extra = rd(r, 3);
    p->sign_hiding = rd(r, 1);
    p->cabac_init = rd(r, 1);
    p->refs = rd_max(r, 14) + 1;
    rd_ue(r);
    p->qp = rd_se(r);
    p->constrained_intra = rd(r, 1);
    p->transform_skip = rd(r, 1);
    p->cu_qp_delta = rd(r, 1);
    p->cu_qp_depth = p->cu_qp_delta ? rd_ue(r) : 0;
    p->cb = rd_se(r);
    p->cr = rd_se(r);
    p->slice_chroma_qp = rd(r, 1);
    p->weighted = rd(r, 1);
    rd(r, 1);
    p->bypass = rd(r, 1);
    if (rd(r, 1)) {
        return "tiles";
    }
    if (rd(r, 1)) {
        return "wavefront rows";
    }
    p->across_slices = rd(r, 1);
    if (rd(r, 1)) {
        p->deblock_override = rd(r, 1);
        p->deblock_off = rd(r, 1);
        if (!p->deblock_off) {
            p->beta = rd_se(r);
            p->tc = rd_se(r);
        }
    }
    if (rd(r, 1)) {
        return "scaling lists";
    }
    p->lists = rd(r, 1);
    p->merge_level = rd_ue(r);
    p->extension = rd(r, 1);
    if (rd(r, 1)) {
        return "a picture header extension";
    }
    return r->bad ? "a malformed picture header" : NULL;
}

/* What the coded blocks depend on and one picture can only have one of. */
static const char *mismatch(const pane_t *a, const pane_t *b) {
    const sps_t *s = &a->sps, *t = &b->sps;
    const pps_t *p = &a->pps, *q = &b->pps;
    if (s->width != t->width || s->height != t->height) {
        return "picture size";
    }
    if (s->depth_y != t->depth_y || s->depth_c != t->depth_c) {
        return "bit depth";
    }
    if (memcmp(s->block, t->block, sizeof(s->block)) != 0) {
        return "block sizes";
    }
#define SAME(of, field) do { if (of##_a->field != of##_b->field) { return #field; } } while (0)
    const sps_t *sps_a = s, *sps_b = t;
    const pps_t *pps_a = p, *pps_b = q;
    SAME(sps, amp);
    SAME(sps, sao);
    SAME(pps, sign_hiding);
    SAME(pps, constrained_intra);
    SAME(pps, transform_skip);
    SAME(pps, cu_qp_delta);
    SAME(pps, cu_qp_depth);
    SAME(pps, bypass);
    SAME(pps, merge_level);
#undef SAME
    return p->cb != q->cb || p->cr != q->cr ? "colour offsets" : NULL;
}

/* ------------------------------------------------------------------------------------ slices of the panes ---- */

static coop_join_result_t unsupported(coop_join_t *j, const char *reason) {
    j->reason = reason;
    return COOP_JOIN_UNSUPPORTED;
}

static const char *read_slice(pane_t *pane, int nal_type, const unsigned char *nal, size_t len, slice_t *s) {
    const sps_t *sps = &pane->sps;
    const pps_t *pps = &pane->pps;
    unsigned char head[HEADER_BYTES];
    uint16_t from[HEADER_BYTES];
    reader_t r = {.p = head, .bits = 8 * unescape(nal + 2, len - 2, head, sizeof(head), from)};
    const unsigned log = sps->block[0] + 3 + sps->block[1], size = 1u << log;
    memset(s, 0, sizeof(*s));
    const bool first = rd(&r, 1);
    if (nal_type >= 16 && nal_type <= 23) {
        rd(&r, 1);
    }
    rd_ue(&r);
    if (!first) {
        if (pps->dependent && rd(&r, 1)) {
            return "dependent slices";
        }
        s->address = rd(&r, bits_for(((sps->width + size - 1) >> log) * ((sps->height + size - 1) >> log)));
    }
    rd(&r, pps->extra);
    s->type = (int) rd_ue(&r);
    if (s->type != 1 && s->type != 2) {
        return "bidirectional pictures";
    }
    if (pps->output) {
        rd(&r, 1);
    }
    rps_t rps = {0};
    if (nal_type != 19 && nal_type != 20) {
        s->poc = rd(&r, sps->poc_bits);
        if (!rd(&r, 1)) {
            read_rps(&r, sps->rps_count, sps, &rps);
        } else {
            const unsigned index = rd(&r, bits_for(sps->rps_count));
            if (index >= sps->rps_count) {
                return "a malformed picture";
            }
            rps = sps->rps[index];
        }
        if (sps->long_term) {
            const unsigned listed = sps->lt_count > 0 ? rd_max(&r, 32) : 0;
            if (listed + rd_max(&r, 32) > 0) {
                return "long-term references";
            }
        }
        s->tmvp = sps->tmvp && rd(&r, 1);
    }
    if (sps->sao) {
        s->sao_y = rd(&r, 1);
        s->sao_c = rd(&r, 1);
    }
    if (s->type == 1) {
        const unsigned refs = rd(&r, 1) ? rd_max(&r, 14) + 1 : pps->refs;
        if (refs != 1) {
            return "more than one reference picture";
        }
        int candidates[MAX_REFS];
        unsigned count = 0;
        for (unsigned i = 0; i < rps.n; ++i) {
            if (rps.used[i]) {
                candidates[count++] = rps.delta[i];
            }
        }
        const unsigned entry = pps->lists && count > 1 && rd(&r, 1) ? rd(&r, bits_for(count)) : 0;
        if (entry >= count) {
            return "a malformed picture";
        }
        s->ref_delta = candidates[entry];
        s->cabac_init = pps->cabac_init && rd(&r, 1);
        if (pps->weighted) {
            const size_t start = r.at;
            rd_ue(&r);
            rd_se(&r);
            const bool luma = rd(&r, 1), chroma = rd(&r, 1);
            for (int i = 0; i < (luma ? 2 : 0) + (chroma ? 4 : 0); ++i) {
                rd_se(&r);
            }
            s->weight_bits = (unsigned) (r.at - start);
            if (r.bad || s->weight_bits > sizeof(s->weights) * 8) {
                return "a malformed picture";
            }
            reader_t w = r;
            w.at = start;
            for (unsigned i = 0; i < s->weight_bits; ++i) {
                s->weights[i >> 3] |= (unsigned char) (rd(&w, 1) << (7 - (i & 7)));
            }
        }
        s->merge = rd_max(&r, 4);
    }
    s->qp_delta = rd_se(&r) + pps->qp;
    if (pps->slice_chroma_qp) {
        s->cb = rd_se(&r);
        s->cr = rd_se(&r);
    }
    s->deblock_off = pps->deblock_off;
    s->beta = pps->beta;
    s->tc = pps->tc;
    if (pps->deblock_override && rd(&r, 1)) {
        s->deblock_off = rd(&r, 1);
        if (!s->deblock_off) {
            s->beta = rd_se(&r);
            s->tc = rd_se(&r);
        }
    }
    s->across = pps->across_slices;
    if (pps->across_slices && (s->sao_y || s->sao_c || !s->deblock_off)) {
        s->across = rd(&r, 1);
    }
    if (pps->extension) {
        for (unsigned n = rd_max(&r, 256); n > 0; --n) {
            rd(&r, 8);
        }
    }
    if (rd(&r, 1) != 1) {
        r.bad = true;
    }
    while ((r.at & 7) != 0) {
        rd(&r, 1);
    }
    if (r.bad || r.at >= r.bits) {
        return "a malformed picture";
    }
    /* The blocks are copied as they are. The byte before them is never zero (it holds the alignment bit), in the
     * stream's header and in ours, so their escaping stays right. */
    const size_t offset = 2 + (size_t) from[r.at >> 3];
    s->data = nal + offset;
    s->len = len - offset;
    for (;;) {
        if (s->len > 3 && s->data[s->len - 1] == 3 && s->data[s->len - 2] == 0 && s->data[s->len - 3] == 0) {
            s->len -= 3; /* cabac_zero_words: padding, and only allowed behind a picture's last slice */
        } else if (s->len > 1 && s->data[s->len - 1] == 0) {
            s->len--;
        } else {
            return NULL;
        }
    }
}

coop_join_t *coop_join_create(bool columns) {
    coop_join_t *j = calloc(1, sizeof(*j));
    if (j != NULL) {
        j->columns = columns;
        coop_join_reset(j);
    }
    return j;
}

static void forget_payloads(coop_join_t *j) {
    for (unsigned i = 0; i < j->payloads; ++i) {
        free(j->payload[i].p);
    }
    j->payloads = 0;
}

void coop_join_destroy(coop_join_t *j) {
    if (j != NULL) {
        forget_payloads(j);
        free(j->units);
        free(j);
    }
}

void coop_join_reset(coop_join_t *j) {
    j->started = false;
    j->poc = 0;
    for (int i = 0; i < 2; ++i) {
        j->pane[i].alive = j->pane[i].pending = false;
        j->pane[i].reference = -1;
    }
}

const char *coop_join_reason(const coop_join_t *j) {
    return j->reason != NULL ? j->reason : "";
}

bool coop_join_complete(const coop_join_t *j) {
    return j->started && (j->pane[0].reference >= 0 || j->pane[0].pending) &&
           (j->pane[1].reference >= 0 || j->pane[1].pending);
}

bool coop_join_size(const coop_join_t *j, unsigned *width, unsigned *height) {
    *width = j->width;
    *height = j->height;
    return j->started;
}

/* Take the geometry from pane 0's stream. */
static const char *begin(coop_join_t *j) {
    const pane_t *first = &j->pane[0];
    const sps_t *s = &first->sps;
    j->min_log = s->block[0] + 3;
    j->ctb_log = j->min_log + s->block[1];
    j->ctb = 1u << j->ctb_log;
    j->pane_w = s->width;
    j->pane_h = s->height;
    if (((j->columns ? s->width : s->height) & (j->ctb - 1)) != 0) {
        return "a picture that does not end on a block at the join";
    }
    for (size_t i = 0; i < sizeof(gaps) / sizeof(gaps[0]); ++i) {
        j->gap = gaps[i];
        j->width = j->columns ? 2 * s->width + 2 * j->gap : s->width;
        j->height = j->columns ? s->height : 2 * s->height + 2 * j->gap;
        if (j->width <= WIDTH_MAX && j->width * j->height <= PICTURE_MAX) {
            break;
        }
    }
    j->cols = (j->width + j->ctb - 1) >> j->ctb_log;
    j->rows = (j->height + j->ctb - 1) >> j->ctb_log;
    if (((j->columns ? s->height : s->width) & ((1u << j->min_log) - 1)) != 0) {
        return "a malformed sequence header";
    }
    j->pps = first->pps;
    /* Slices say for themselves whether they use these. */
    j->pps.weighted = true;
    j->pps.across_slices = true;
    forget_payloads(j);
    free(j->units);
    j->units = malloc(sizeof(unit_t) * ((size_t) (j->cols << j->ctb_log) >> j->min_log) *
                      ((size_t) (j->rows << j->ctb_log) >> j->min_log));
    return j->units == NULL ? "a lack of memory" : NULL;
}

coop_join_result_t coop_join_put(coop_join_t *j, int index, const unsigned char *au, size_t len) {
    pane_t *pane = &j->pane[index];
    bool idr = false, seen = false;
    pane->slices = 0;
    pane->pending = false;
    pane->intra = true;
    size_t start = 0;
    for (size_t i = 0; i + 3 < len; ++i) {
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
            start = i + 3;
            break;
        }
    }
    while (start > 0 && start + 2 < len) {
        size_t end = len, next = 0;
        for (const unsigned char *p = au + start; (p = memchr(p, 1, (size_t) (au + len - p))) != NULL; ++p) {
            if (p - (au + start) >= 2 && p[-1] == 0 && p[-2] == 0) {
                end = (size_t) (p - 2 - au);
                next = end + 3;
                break;
            }
        }
        while (end > start && au[end - 1] == 0) {
            end--;
        }
        const unsigned char *nal = au + start;
        const size_t size = end - start;
        start = next;
        if (size < 3) {
            continue;
        }
        const int type = nal[0] >> 1 & 0x3F;
        if (type == 33 || type == 34) {
            unsigned char raw[HEADER_BYTES];
            reader_t r = {.p = raw, .bits = 8 * unescape(nal + 2, size - 2, raw, sizeof(raw), NULL)};
            const char *why;
            if (type == 33) {
                sps_t sps;
                why = read_sps(&r, &sps);
                if (why == NULL && j->started && index == 0 && pane->have_sps &&
                    (sps.width != pane->sps.width || sps.height != pane->sps.height)) {
                    why = "a change of picture size";
                }
                pane->sps = sps;
                pane->have_sps = why == NULL;
            } else {
                why = read_pps(&r, &pane->pps);
                pane->have_pps = why == NULL;
            }
            if (why != NULL) {
                pane->alive = false;
                return unsupported(j, why);
            }
            continue;
        }
        if (type >= 32) {
            continue;
        }
        if (!pane->have_sps || !pane->have_pps || pane->slices == MAX_SLICES) {
            pane->alive = false;
            return COOP_JOIN_BROKEN;
        }
        seen = true;
        idr = type == 19 || type == 20;
        if (!idr && !pane->alive) {
            return COOP_JOIN_BROKEN;
        }
        slice_t *s = &pane->slice[pane->slices];
        const char *why = read_slice(pane, type, nal, size, s);
        if (why != NULL) {
            pane->alive = false;
            return unsupported(j, why);
        }
        if (s->type == 1) {
            pane->intra = false;
            /* R' holds the newest picture only. Anything else (a host that repaired a loss by reaching further back)
             * needs a keyframe. */
            if (((s->poc + (unsigned) s->ref_delta - pane->last_poc) & ((1u << pane->sps.poc_bits) - 1)) != 0) {
                pane->alive = false;
                return COOP_JOIN_BROKEN;
            }
        }
        pane->slices++;
    }
    if (!seen || pane->slice[0].address != 0) {
        pane->alive = false;
        return COOP_JOIN_BROKEN;
    }
    if (!j->started) {
        if (index != 0) {
            pane->alive = false;
            return COOP_JOIN_BROKEN;
        }
        const char *why = begin(j);
        if (why != NULL) {
            return unsupported(j, why);
        }
        j->started = true;
        j->poc = 0;
    } else if (idr) {
        /* Pane 0's own values are what the joined stream was opened with. */
        const pane_t opened = {.sps = j->pane[0].sps, .pps = j->pps};
        const char *why = mismatch(&opened, pane);
        if (why != NULL) {
            pane->alive = false;
            return unsupported(j, why);
        }
        /* Decides how some large flat intra blocks are smoothed: off by a level or two at most, until the next one. */
        j->reason = opened.sps.strong_intra != pane->sps.strong_intra ? "intra smoothing differs, pane 0's is used" : NULL;
    }
    pane->alive = true;
    pane->pending = true;
    pane->last_poc = pane->slice[0].poc;
    return COOP_JOIN_OK;
}

/* --------------------------------------------------------------------- our own slices: entropy coder and blocks ---- */

static const uint8_t range_lps[64][4] = {
        {128, 176, 208, 240}, {128, 167, 197, 227}, {128, 158, 187, 216}, {123, 150, 178, 205}, {116, 142, 169, 195},
        {111, 135, 160, 185}, {105, 128, 152, 175}, {100, 122, 144, 166}, {95, 116, 137, 158}, {90, 110, 130, 150},
        {85, 104, 123, 142}, {81, 99, 117, 135}, {77, 94, 111, 128}, {73, 89, 105, 122}, {69, 85, 100, 116},
        {66, 80, 95, 110}, {62, 76, 90, 104}, {59, 72, 86, 99}, {56, 69, 81, 94}, {53, 65, 77, 89}, {51, 62, 73, 85},
        {48, 59, 69, 80}, {46, 56, 66, 76}, {43, 53, 63, 72}, {41, 50, 59, 69}, {39, 48, 56, 65}, {37, 45, 54, 62},
        {35, 43, 51, 59}, {33, 41, 48, 56}, {32, 39, 46, 53}, {30, 37, 43, 50}, {29, 35, 41, 48}, {27, 33, 39, 45},
        {26, 31, 37, 43}, {24, 30, 35, 41}, {23, 28, 33, 39}, {22, 27, 32, 37}, {21, 26, 30, 35}, {20, 24, 29, 33},
        {19, 23, 27, 31}, {18, 22, 26, 30}, {17, 21, 25, 28}, {16, 20, 23, 27}, {15, 19, 22, 25}, {14, 18, 21, 24},
        {14, 17, 20, 23}, {13, 16, 19, 22}, {12, 15, 18, 21}, {12, 14, 17, 20}, {11, 14, 16, 19}, {11, 13, 15, 18},
        {10, 12, 15, 17}, {10, 12, 14, 16}, {9, 11, 13, 15}, {9, 11, 12, 14}, {8, 10, 12, 14}, {8, 9, 11, 13},
        {7, 9, 11, 12}, {7, 9, 10, 12}, {7, 8, 10, 11}, {6, 8, 9, 11}, {6, 7, 9, 10}, {6, 7, 8, 9}, {2, 2, 2, 2}};
static const uint8_t next_lps[64] = {
        0, 0, 1, 2, 2, 4, 4, 5, 6, 7, 8, 9, 9, 11, 11, 12, 13, 13, 15, 15, 16, 16, 18, 18, 19, 19, 21, 21, 22, 22, 23, 24,
        24, 25, 26, 26, 27, 27, 28, 29, 29, 30, 30, 30, 31, 32, 32, 33, 33, 33, 34, 34, 35, 35, 35, 36, 36, 36, 37, 37,
        37, 38, 38, 63};

enum {
    CX_SPLIT, CX_SKIP = CX_SPLIT + 3, CX_PRED = CX_SKIP + 3, CX_PART, CX_INTRA, CX_CHROMA, CX_MERGE, CX_MVD0, CX_MVD1,
    CX_REF, CX_MVP = CX_REF + 2, CX_ROOT, CX_TREE, CX_LUMA = CX_TREE + 3, CX_CBF = CX_LUMA + 2, CX_BYPASS, CONTEXTS
};
/* The standard's initial values for I slices and for P slices without cabac_init_flag. */
static const uint8_t initial[2][CONTEXTS] = {
        {139, 141, 157, 154, 154, 154, 154, 184, 184, 63, 154, 154, 154, 154, 154, 154, 154, 153, 138, 138, 111, 141, 94,
                154},
        {107, 139, 126, 197, 185, 201, 149, 154, 154, 152, 110, 140, 198, 153, 153, 168, 79, 124, 138, 94, 153, 111, 149,
                154}};

typedef struct {
    unsigned char *p;
    size_t cap, bits;
    unsigned low, range, outstanding;
    bool first, failed;
    uint8_t state[CONTEXTS], most[CONTEXTS];
} coder_t;

static void put_bit(coder_t *c, unsigned b) {
    if ((c->bits >> 3) >= c->cap) {
        unsigned char *grown = realloc(c->p, c->cap * 2 + 256);
        if (grown == NULL) {
            c->failed = true;
            return;
        }
        c->p = grown;
        c->cap = c->cap * 2 + 256;
    }
    if ((c->bits & 7) == 0) {
        c->p[c->bits >> 3] = 0;
    }
    c->p[c->bits >> 3] |= (unsigned char) (b << (7 - (c->bits & 7)));
    c->bits++;
}

static void put_carry(coder_t *c, unsigned b) {
    if (c->first) {
        c->first = false;
    } else {
        put_bit(c, b);
    }
    while (c->outstanding > 0) {
        put_bit(c, 1 - b);
        c->outstanding--;
    }
}

static void renormalise(coder_t *c) {
    while (c->range < 256) {
        if (c->low < 256) {
            put_carry(c, 0);
        } else if (c->low >= 512) {
            c->low -= 512;
            put_carry(c, 1);
        } else {
            c->low -= 256;
            c->outstanding++;
        }
        c->range <<= 1;
        c->low <<= 1;
    }
}

static void code(coder_t *c, int context, unsigned b) {
    uint8_t *state = &c->state[context], *most = &c->most[context];
    const unsigned lps = range_lps[*state][c->range >> 6 & 3];
    c->range -= lps;
    if (b != *most) {
        c->low += c->range;
        c->range = lps;
        if (*state == 0) {
            *most ^= 1;
        }
        *state = next_lps[*state];
    } else if (*state < 62) {
        ++*state;
    }
    renormalise(c);
}

static void code_plain(coder_t *c, unsigned v, unsigned n) {
    while (n-- > 0) {
        c->low <<= 1;
        if ((v >> n & 1u) != 0) {
            c->low += c->range;
        }
        if (c->low >= 1024) {
            put_carry(c, 1);
            c->low -= 1024;
        } else if (c->low < 512) {
            put_carry(c, 0);
        } else {
            c->low -= 512;
            c->outstanding++;
        }
    }
}

static void code_end(coder_t *c, bool last) {
    c->range -= 2;
    if (!last) {
        renormalise(c);
        return;
    }
    c->low += c->range;
    c->range = 2;
    renormalise(c);
    put_carry(c, c->low >> 9 & 1);
    put_bit(c, c->low >> 8 & 1);
    put_bit(c, 1);
    while ((c->bits & 7) != 0 && !c->failed) {
        put_bit(c, 0);
    }
}

typedef enum {
    FLAT,    /* covers what nothing reads */
    DISPLAY, /* D */
    EDGES,   /* the gap of R' */
} plan_t;

typedef struct {
    const coop_join_t *j;
    const pps_t *pps;
    coder_t c;
    plan_t plan;
    bool inter;
    unsigned refs, w, h, stride;
    uint8_t source[2]; /* DISPLAY: the reference that holds each pane */
} painter_t;

/* Where the block at (x, y) of the painted area comes from. */
static unit_t want(const painter_t *t, unsigned x, unsigned y) {
    const coop_join_t *j = t->j;
    const int pane = (int) (j->columns ? j->pane_w : j->pane_h);
    const int along = (int) (j->columns ? x : y), gap = (int) j->gap;
    unit_t u = {.intra = 1, .mode = 1};
    int move;
    if (t->plan == FLAT) {
        return u;
    }
    if (t->plan == DISPLAY) {
        if (along >= 2 * pane) {
            u.mode = j->columns ? 10 : 26; /* repeat what is left of it, or above it */
            return u;
        }
        u.ref = t->source[along >= pane];
        move = along < pane ? pane + 2 * gap : -pane;
    } else {
        /* First half: D's fill, the last line of the pane before the gap. Second half: from beyond D's top or left
         * edge, which is where the pane behind the gap is shown. */
        move = along < gap ? pane : -(pane + 2 * gap + 16);
    }
    u.intra = 0;
    u.mode = 1;
    u.x = j->columns ? move : 0;
    u.y = j->columns ? 0 : move;
    return u;
}

static bool same_motion(const unit_t *a, const unit_t *b) {
    return !a->intra && !b->intra && a->ref == b->ref && a->x == b->x && a->y == b->y;
}

static void paint_motion(painter_t *t, const unit_t *u, const unit_t *near) {
    coder_t *c = &t->c;
    const int d[2] = {4 * (u->x - (near != NULL ? near->x : 0)), 4 * (u->y - (near != NULL ? near->y : 0))};
    code(c, CX_MERGE, 0);
    for (unsigned i = 0; i + 1 < t->refs; ++i) {
        const bool more = i < u->ref;
        if (i < 2) {
            code(c, CX_REF + (int) i, more);
        } else {
            code_plain(c, more, 1);
        }
        if (!more) {
            break;
        }
    }
    unsigned size[2] = {(unsigned) abs(d[0]), (unsigned) abs(d[1])};
    code(c, CX_MVD0, size[0] > 0);
    code(c, CX_MVD0, size[1] > 0);
    for (int i = 0; i < 2; ++i) {
        if (size[i] > 0) {
            code(c, CX_MVD1, size[i] > 1);
        }
    }
    for (int i = 0; i < 2; ++i) {
        if (size[i] == 0) {
            continue;
        }
        if (size[i] > 1) {
            unsigned v = size[i] - 2, k = 1;
            while (v >= 1u << k) {
                code_plain(c, 1, 1);
                v -= 1u << k++;
            }
            code_plain(c, 0, 1);
            code_plain(c, v, k);
        }
        code_plain(c, d[i] < 0, 1);
    }
    /* The first predictor is a neighbour's motion; without a neighbour the second one is zero, whatever the first. */
    code(c, CX_MVP, near == NULL);
    code(c, CX_ROOT, 0);
}

static void paint_intra(painter_t *t, const unit_t *u, const unit_t *left, const unit_t *above, unsigned log) {
    coder_t *c = &t->c;
    const uint8_t a = left != NULL ? left->mode : 1, b = above != NULL ? above->mode : 1;
    uint8_t likely[3];
    if (a == b) {
        likely[0] = a < 2 ? 0 : a;
        likely[1] = a < 2 ? 1 : (uint8_t) (2 + (a + 29) % 32);
        likely[2] = a < 2 ? 26 : (uint8_t) (2 + (a - 2 + 1) % 32);
    } else {
        likely[0] = a;
        likely[1] = b;
        likely[2] = a != 0 && b != 0 ? 0 : a != 1 && b != 1 ? 1 : 26;
    }
    int hit = -1;
    unsigned rest = u->mode;
    for (int i = 0; i < 3; ++i) {
        if (likely[i] == u->mode) {
            hit = i;
        }
        rest -= likely[i] < u->mode;
    }
    code(c, CX_INTRA, hit >= 0);
    if (hit >= 0) {
        code_plain(c, hit > 0, 1);
        if (hit > 0) {
            code_plain(c, hit == 2, 1);
        }
    } else {
        code_plain(c, rest, 5);
    }
    code(c, CX_CHROMA, 0);
    /* The transform tree: split down to the largest transform, nothing coded in any of it. */
    const unsigned *block = t->j->pane[0].sps.block;
    const unsigned min = block[2] + 2, max = min + block[3];
    unsigned leaves = 1, depth = 0;
    for (; log > max; --log, ++depth) {
        if (depth == 0) {
            code(c, CX_CBF, 0);
            code(c, CX_CBF, 0);
        }
        leaves *= 4;
    }
    for (; leaves > 0; --leaves) {
        if (log > min && depth < block[5]) {
            code(c, CX_TREE + 5 - (int) log, 0);
        }
        if (depth == 0) {
            code(c, CX_CBF, 0);
            code(c, CX_CBF, 0);
        }
        code(c, depth == 0 ? CX_LUMA + 1 : CX_LUMA, 0);
    }
}

static void paint_block(painter_t *t, unsigned x, unsigned y, unsigned log, unsigned depth) {
    const coop_join_t *j = t->j;
    const unsigned size = 1u << log, unit = j->min_log;
    if (x >= t->w || y >= t->h) {
        return;
    }
    if (x + size > t->w || y + size > t->h) {
        /* Past the picture's edge a block is split without saying so. */
        for (unsigned i = 0; i < 4; ++i) {
            paint_block(t, x + (i & 1) * size / 2, y + (i >> 1) * size / 2, log - 1, depth + 1);
        }
        return;
    }
    coder_t *c = &t->c;
#define UNIT(px, py) (&j->units[((size_t) (py) >> unit) * t->stride + ((px) >> unit)])
    const unit_t *left0 = x > 0 ? UNIT(x - 1, y) : NULL, *above0 = y > 0 ? UNIT(x, y - 1) : NULL;
    const unit_t *left = x > 0 ? UNIT(x - 1, y + size - 1) : NULL, *above = y > 0 ? UNIT(x + size - 1, y - 1) : NULL;
    if (log > unit) {
        code(c, CX_SPLIT + (left0 != NULL && left0->depth > depth) + (above0 != NULL && above0->depth > depth), 0);
    }
    unit_t u = want(t, x, y);
    u.depth = (uint8_t) depth;
    const unit_t *near = left != NULL && !left->intra ? left : above != NULL && !above->intra ? above : NULL;
    u.skip = near != NULL && same_motion(&u, near) && t->pps->merge_level + 2 <= log;
    if (t->pps->bypass) {
        code(c, CX_BYPASS, 0);
    }
    if (t->inter) {
        code(c, CX_SKIP + (left0 != NULL && left0->skip) + (above0 != NULL && above0->skip), u.skip);
    }
    if (!u.skip) {
        if (t->inter) {
            code(c, CX_PRED, u.intra);
        }
        if (!u.intra || log == unit) {
            code(c, CX_PART, 1);
        }
        if (u.intra) {
            paint_intra(t, &u, left, (y & (j->ctb - 1)) != 0 ? above : NULL, log);
        } else {
            paint_motion(t, &u, near);
        }
    }
    for (unsigned v = 0; v < size >> unit; ++v) {
        unit_t *row = UNIT(x, y + (v << unit));
        for (unsigned h = 0; h < size >> unit; ++h) {
            row[h] = u;
        }
    }
#undef UNIT
}

/* The blocks of one of our slices, escaped. They depend on nothing but the key, so each is made once. */
static const payload_t *paint(coop_join_t *j, plan_t plan, const pps_t *pps, bool inter, unsigned refs,
                              const uint8_t source[2], unsigned w, unsigned h) {
    const uint32_t key = 1u | (uint32_t) plan << 1 | (uint32_t) inter << 3 | refs << 4 | (uint32_t) source[0] << 8 |
                         (uint32_t) source[1] << 12 | (uint32_t) (pps == &j->pps) << 16 |
                         (uint32_t) (plan == FLAT && (j->columns ? w : h) == 2 * j->gap) << 17;
    for (unsigned i = 0; i < j->payloads; ++i) {
        if (j->payload[i].key == key) {
            return &j->payload[i];
        }
    }
    if (j->payloads == PAYLOADS) {
        forget_payloads(j);
    }
    painter_t t = {.j = j, .pps = pps, .plan = plan, .inter = inter, .refs = refs, .w = w, .h = h,
                   .stride = ((w + j->ctb - 1) >> j->ctb_log << j->ctb_log) >> j->min_log,
                   .source = {source[0], source[1]}, .c = {.range = 510, .first = true}};
    int qp = 26 + pps->qp;
    qp = qp < 0 ? 0 : qp > 51 ? 51 : qp;
    for (int i = 0; i < CONTEXTS; ++i) {
        const int v = initial[inter][i];
        int state = (((v >> 4) * 5 - 45) * qp >> 4) + ((v & 15) << 3) - 16;
        state = state < 1 ? 1 : state > 126 ? 126 : state;
        t.c.most[i] = state > 63;
        t.c.state[i] = (uint8_t) (state > 63 ? state - 64 : 63 - state);
    }
    for (unsigned y = 0; y < h; y += j->ctb) {
        for (unsigned x = 0; x < w; x += j->ctb) {
            paint_block(&t, x, y, j->ctb_log, 0);
            code_end(&t.c, x + j->ctb >= w && y + j->ctb >= h);
        }
    }
    const size_t raw = t.c.bits >> 3;
    unsigned char *escaped = t.c.failed ? NULL : malloc(raw + raw / 2 + 1);
    if (escaped == NULL) {
        free(t.c.p);
        return NULL;
    }
    size_t n = 0;
    unsigned zeros = 0;
    for (size_t i = 0; i < raw; ++i) {
        if (zeros >= 2 && t.c.p[i] <= 3) {
            escaped[n++] = 3;
            zeros = 0;
        }
        escaped[n++] = t.c.p[i];
        zeros = t.c.p[i] == 0 ? zeros + 1 : 0;
    }
    free(t.c.p);
    payload_t *made = &j->payload[j->payloads++];
    *made = (payload_t) {.p = escaped, .len = n, .key = key};
    return made;
}

/* ------------------------------------------------------------------------------------------ the pictures ---- */

typedef struct {
    unsigned char *p;
    size_t cap, len;
    bool full;
} output_t;

static void put_nal(output_t *o, int type, const writer_t *head, const unsigned char *data, size_t len) {
    const size_t bytes = head->bits >> 3;
    if (o->full || head->bits >= sizeof(head->p) * 8 || o->cap - o->len < 6 + bytes + bytes / 2 + 1 + len) {
        o->full = true;
        return;
    }
    unsigned char *p = o->p + o->len;
    const unsigned char start[6] = {0, 0, 0, 1, (unsigned char) (type << 1), 1};
    memcpy(p, start, sizeof(start));
    p += sizeof(start);
    unsigned zeros = 0;
    for (size_t i = 0; i < bytes; ++i) {
        if (zeros >= 2 && head->p[i] <= 3) {
            *p++ = 3;
            zeros = 0;
        }
        *p++ = head->p[i];
        zeros = head->p[i] == 0 ? zeros + 1 : 0;
    }
    if (len > 0) {
        memcpy(p, data, len);
        p += len;
    }
    o->len = (size_t) (p - o->p);
}

typedef struct {
    int type; /* of the NAL units */
    int poc;
    bool shown, own_pps;
    int before;             /* the short-term reference, -1 for none: always the picture just before this one */
    int kept[3];            /* long-term references */
    bool used[3];
    unsigned kept_count;
    bool tmvp;
    unsigned written;       /* slices so far */
} picture_t;

static unsigned references(const picture_t *p) {
    unsigned n = p->before >= 0;
    for (unsigned i = 0; i < p->kept_count; ++i) {
        n += p->used[i];
    }
    return n;
}

/* Where a kept picture stands in the default list: the short-term one first, then these in order. */
static unsigned position(const picture_t *p, int poc) {
    unsigned n = p->before >= 0;
    for (unsigned i = 0; i < p->kept_count && p->kept[i] != poc; ++i) {
        n += p->used[i];
    }
    return n;
}

static void slice_start(const coop_join_t *j, picture_t *p, writer_t *w, unsigned address, int slice_type, bool tmvp) {
    const bool first = p->written++ == 0;
    memset(w, 0, sizeof(*w));
    wr(w, first, 1);
    if (p->type >= 16) {
        wr(w, 0, 1);
    }
    wr_ue(w, p->own_pps);
    if (!first) {
        wr(w, address, bits_for(j->cols * j->rows));
    }
    wr_ue(w, (unsigned) slice_type);
    wr(w, p->shown, 1);
    if (p->type >= 16) {
        return;
    }
    wr(w, (unsigned) p->poc & ((1u << POC_BITS) - 1), POC_BITS);
    wr(w, 0, 1);
    wr_ue(w, p->before >= 0);
    wr_ue(w, 0);
    if (p->before >= 0) {
        wr_ue(w, (unsigned) (p->poc - p->before - 1));
        wr(w, 1, 1);
    }
    wr_ue(w, p->kept_count);
    for (unsigned i = 0; i < p->kept_count; ++i) {
        wr(w, (unsigned) p->kept[i] & ((1u << POC_BITS) - 1), POC_BITS);
        wr(w, p->used[i], 1);
        wr(w, 0, 1);
    }
    wr(w, tmvp, 1);
}

/* One of our own slices over a rectangle of whole blocks. */
static bool put_own(coop_join_t *j, output_t *o, picture_t *p, unsigned address, plan_t plan, const uint8_t source[2],
                    unsigned w, unsigned h) {
    static const uint8_t none[2] = {0, 0};
    static const pps_t plain = {0};
    const pps_t *pps = p->own_pps ? &plain : &j->pps;
    const bool inter = plan != FLAT;
    const unsigned total = inter ? references(p) : 0;
    /* EDGES needs D alone. With temporal motion prediction on, every slice of the picture must name the same picture for
     * it, so the panes' reference goes on the list too. */
    const unsigned refs = plan == EDGES && !(p->tmvp && total > 1) ? 1 : plan == EDGES ? 2 : total;
    writer_t x;
    slice_start(j, p, &x, address, inter ? 1 : 2, p->tmvp);
    if (j->pane[0].sps.sao) {
        wr(&x, 0, 2);
    }
    if (inter) {
        wr(&x, refs > 1, 1);
        if (refs > 1) {
            wr_ue(&x, refs - 1);
        }
        if (total > 1) {
            wr(&x, 0, 1);
        }
        if (pps->cabac_init) {
            wr(&x, 0, 1);
        }
        if (p->tmvp && refs > 1) {
            wr_ue(&x, 1);
        }
        if (pps->weighted) {
            wr_ue(&x, 0);
            wr_se(&x, 0);
            wr(&x, 0, 2 * refs);
        }
        wr_ue(&x, 4);
    }
    wr_se(&x, 0);
    if (pps->slice_chroma_qp) {
        wr_se(&x, 0);
        wr_se(&x, 0);
    }
    if (!p->own_pps) {
        /* Deblocking stays on so that the next flag is written: it keeps every filter off the panes' edges. */
        wr(&x, 1, 1);
        wr(&x, 0, 1);
        const slice_t *before = &j->pane[1].slice[0];
        const bool same = j->pane[1].pending && !before->deblock_off;
        /* FFmpeg filters the last columns of a tile with the next one's strength: give it the same. */
        wr_se(&x, same ? before->beta : 0);
        wr_se(&x, same ? before->tc : 0);
        if (pps->across_slices) {
            wr(&x, 0, 1);
        }
        if (j->columns) {
            wr_ue(&x, 0);
        }
    }
    wr_align(&x);
    const payload_t *blocks = paint(j, plan, pps, inter, refs, source != NULL ? source : none, w, h);
    if (blocks == NULL) {
        return false;
    }
    put_nal(o, p->type, &x, blocks->p, blocks->len);
    return true;
}

static void put_pane(coop_join_t *j, output_t *o, picture_t *p, int index) {
    const pane_t *pane = &j->pane[index];
    const unsigned gap = 2 * j->gap >> j->ctb_log;
    const unsigned pane_cols = (j->pane_w + j->ctb - 1) >> j->ctb_log;
    const unsigned pane_rows = (j->pane_h + j->ctb - 1) >> j->ctb_log;
    for (unsigned i = 0; i < pane->slices; ++i) {
        const slice_t *s = &pane->slice[i];
        unsigned address = s->address;
        if (j->columns) {
            address = address / pane_cols * j->cols + address % pane_cols + (index == 0 ? pane_cols + gap : 0);
        } else if (index == 0) {
            address += (pane_rows + gap) * j->cols;
        }
        writer_t x;
        /* The standard wants one value for the whole picture; two PCs may differ, and each slice is decoded by its own. */
        slice_start(j, p, &x, address, s->type, s->type == 1 ? s->tmvp : p->tmvp);
        if (pane->sps.sao) {
            wr(&x, s->sao_y, 1);
            wr(&x, s->sao_c, 1);
        }
        if (s->type == 1) {
            const unsigned total = references(p);
            wr(&x, 0, 1);
            if (total > 1) {
                wr(&x, 1, 1);
                wr(&x, position(p, pane->reference), bits_for(total));
            }
            if (j->pps.cabac_init) {
                wr(&x, s->cabac_init, 1);
            }
            if (s->weight_bits > 0) {
                for (unsigned b = 0; b < s->weight_bits; ++b) {
                    wr(&x, s->weights[b >> 3] >> (7 - (b & 7)) & 1u, 1);
                }
            } else {
                wr_ue(&x, 0);
                wr_se(&x, 0);
                wr(&x, 0, 2);
            }
            wr_ue(&x, s->merge);
        }
        wr_se(&x, s->qp_delta - j->pps.qp);
        if (j->pps.slice_chroma_qp) {
            wr_se(&x, s->cb);
            wr_se(&x, s->cr);
        }
        wr(&x, 1, 1);
        wr(&x, s->deblock_off, 1);
        if (!s->deblock_off) {
            wr_se(&x, s->beta);
            wr_se(&x, s->tc);
        }
        if (j->pps.across_slices && (s->sao_y || s->sao_c || !s->deblock_off)) {
            wr(&x, s->address != 0 && s->across, 1);
        }
        if (j->columns) {
            wr_ue(&x, 0);
        }
        wr_align(&x);
        put_nal(o, p->type, &x, s->data, s->len);
    }
}

/* R and R': the panes that have a new picture, and the gap between them. */
static bool put_panes(coop_join_t *j, output_t *o, picture_t *p, plan_t gap) {
    const unsigned pane_cols = (j->pane_w + j->ctb - 1) >> j->ctb_log;
    const unsigned pane_rows = (j->pane_h + j->ctb - 1) >> j->ctb_log;
    const unsigned behind = j->columns ? pane_cols : pane_rows * j->cols;
    const unsigned wide = 2 * j->gap >> j->ctb_log;
    const unsigned far = j->columns ? pane_cols + wide : (pane_rows + wide) * j->cols;
    bool ok = true;
    if (j->pane[1].pending) {
        put_pane(j, o, p, 1);
    } else {
        ok = put_own(j, o, p, 0, FLAT, NULL, j->pane_w, j->pane_h);
    }
    ok = ok && put_own(j, o, p, behind, gap, NULL, j->columns ? 2 * j->gap : j->width, j->columns ? j->height : 2 * j->gap);
    if (j->pane[0].pending) {
        put_pane(j, o, p, 0);
    } else {
        ok = ok && put_own(j, o, p, far, FLAT, NULL, j->pane_w, j->pane_h);
    }
    return ok;
}

static unsigned level(const coop_join_t *j) {
    /* Three pictures for every one at 60 a second. The decoder is told what it will get, not what the host was asked. */
    const uint64_t size = (uint64_t) j->width * j->height;
    static const struct {
        unsigned idc;
        uint64_t size, rate;
    } levels[] = {{120, 2228224, 133693440}, {123, 2228224, 267386880}, {150, 8912896, 267386880},
                  {153, 8912896, 534773760}, {156, 8912896, 1069547520}, {180, 35651584, 1069547520},
                  {183, 35651584, 2139095040}};
    for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); ++i) {
        if (size <= levels[i].size && size * 180 <= levels[i].rate) {
            return levels[i].idc;
        }
    }
    return 186;
}

static void put_parameters(coop_join_t *j, output_t *o) {
    const sps_t *s = &j->pane[0].sps;
    writer_t x = {.bits = 0};
    const unsigned idc = level(j);
#define PROFILE() do { for (int i = 0; i < 11; ++i) { wr(&x, s->ptl[i], 8); } wr(&x, idc, 8); } while (0)
    wr(&x, 0, 4);
    wr(&x, 3, 2);
    wr(&x, 0, 9);
    wr(&x, 1, 1);
    wr(&x, 0xFFFF, 16);
    PROFILE();
    wr(&x, 1, 1);
    wr_ue(&x, 5);
    wr_ue(&x, 0);
    wr_ue(&x, 0);
    wr(&x, 0, 6);
    wr_ue(&x, 0);
    wr(&x, 0, 2);
    wr_align(&x);
    put_nal(o, 32, &x, NULL, 0);

    memset(&x, 0, sizeof(x));
    wr(&x, 1, 8); /* id 0, one layer, nested */
    PROFILE();
#undef PROFILE
    wr_ue(&x, 0);
    wr_ue(&x, 1);
    wr_ue(&x, j->width);
    wr_ue(&x, j->height);
    wr(&x, 1, 1);
    wr_ue(&x, 0);
    wr_ue(&x, (s->crop_right + (j->columns ? 2 * j->gap : 0)) / 2);
    wr_ue(&x, 0);
    wr_ue(&x, (s->crop_bottom + (j->columns ? 0 : 2 * j->gap)) / 2);
    wr_ue(&x, s->depth_y);
    wr_ue(&x, s->depth_c);
    wr_ue(&x, POC_BITS - 4);
    wr(&x, 1, 1);
    wr_ue(&x, 5); /* the current picture, D, R, and the newest picture of each pane: five, and one to spare */
    wr_ue(&x, 0);
    wr_ue(&x, 0);
    for (int i = 0; i < 6; ++i) {
        wr_ue(&x, s->block[i]);
    }
    wr(&x, 0, 1);
    wr(&x, s->amp, 1);
    wr(&x, s->sao, 1);
    wr(&x, 0, 1);
    wr_ue(&x, 0);
    wr(&x, 1, 1);
    wr_ue(&x, 0);
    wr(&x, 1, 1);
    wr(&x, s->strong_intra, 1);
    wr(&x, s->vui_bits > 0, 1);
    if (s->vui_bits > 0) {
        for (unsigned b = 0; b < s->vui_bits; ++b) {
            wr(&x, s->vui[b >> 3] >> (7 - (b & 7)) & 1u, 1);
        }
        wr(&x, 0, 6); /* no field, window, timing or restriction information */
    }
    wr(&x, 0, 1);
    wr_align(&x);
    put_nal(o, 33, &x, NULL, 0);

    for (unsigned own = 0; own < 2; ++own) {
        static const pps_t plain = {0};
        const pps_t *p = own ? &plain : &j->pps;
        memset(&x, 0, sizeof(x));
        wr_ue(&x, own);
        wr_ue(&x, 0);
        wr(&x, 0, 1);
        wr(&x, 1, 1); /* pictures say whether they are shown */
        wr(&x, 0, 3);
        wr(&x, p->sign_hiding, 1);
        wr(&x, p->cabac_init, 1);
        wr_ue(&x, 0);
        wr_ue(&x, 0);
        wr_se(&x, p->qp);
        wr(&x, p->constrained_intra, 1);
        wr(&x, p->transform_skip, 1);
        wr(&x, p->cu_qp_delta, 1);
        if (p->cu_qp_delta) {
            wr_ue(&x, p->cu_qp_depth);
        }
        wr_se(&x, p->cb);
        wr_se(&x, p->cr);
        wr(&x, p->slice_chroma_qp, 1);
        wr(&x, p->weighted, 1);
        wr(&x, 0, 1);
        wr(&x, p->bypass, 1);
        const bool tiles = j->columns && !own;
        wr(&x, tiles, 1);
        wr(&x, 0, 1);
        if (tiles) {
            wr_ue(&x, 2);
            wr_ue(&x, 0);
            wr(&x, 0, 1);
            wr_ue(&x, (j->pane_w >> j->ctb_log) - 1);
            wr_ue(&x, (2 * j->gap >> j->ctb_log) - 1);
            wr(&x, 0, 1);
        }
        wr(&x, p->across_slices, 1);
        wr(&x, 1, 1);
        wr(&x, !own, 1);
        wr(&x, own, 1);
        if (!own) {
            wr_se(&x, 0);
            wr_se(&x, 0);
        }
        wr(&x, 0, 1);
        wr(&x, 1, 1);
        wr_ue(&x, p->merge_level);
        wr(&x, 0, 2);
        wr_align(&x);
        put_nal(o, 34, &x, NULL, 0);
    }
}

static void keep(picture_t *p, int poc, bool used) {
    if (poc < 0) {
        return;
    }
    for (unsigned i = 0; i < p->kept_count; ++i) {
        if (p->kept[i] == poc) {
            p->used[i] |= used;
            return;
        }
    }
    p->kept[p->kept_count] = poc;
    p->used[p->kept_count++] = used;
}

size_t coop_join_emit(coop_join_t *j, bool show, unsigned char *out, size_t cap, size_t size[3]) {
    pane_t *a = &j->pane[0], *b = &j->pane[1];
    size[0] = size[1] = size[2] = 0;
    if (!j->started || (!a->pending && !b->pending)) {
        return 0;
    }
    output_t o = {.p = out, .cap = cap};
    const int base = j->poc;
    bool ok = true, tmvp = false, predicted = false;
    for (int i = 0; i < 2; ++i) {
        const pane_t *pane = &j->pane[i];
        for (unsigned s = 0; pane->pending && s < pane->slices; ++s) {
            tmvp |= pane->slice[s].type == 1 && pane->slice[s].tmvp;
            predicted |= pane->slice[s].type == 1;
        }
    }
    if (base == 0) {
        put_parameters(j, &o);
    }
    picture_t r = {.type = base == 0 ? 19 : 1, .poc = base, .before = -1, .tmvp = tmvp};
    keep(&r, a->reference, a->pending && !a->intra);
    keep(&r, b->reference, b->pending && !b->intra);
    ok = put_panes(j, &o, &r, FLAT);
    size[0] = o.len;

    picture_t d = {.type = 1, .poc = base + 1, .shown = show, .own_pps = true, .before = -1};
    keep(&d, a->reference, !a->pending);
    keep(&d, b->reference, !b->pending);
    keep(&d, base, true);
    /* A pane that never had a picture is hidden behind show = false or shown flat, from R. */
    const uint8_t source[2] = {
            (uint8_t) position(&d, a->pending || a->reference < 0 ? base : a->reference),
            (uint8_t) position(&d, b->pending || b->reference < 0 ? base : b->reference)};
    ok = ok && put_own(j, &o, &d, 0, DISPLAY, source, j->width, j->height);
    size[1] = o.len - size[0];

    picture_t again = {.type = 1, .poc = base + 2, .before = base + 1, .tmvp = tmvp && predicted};
    for (unsigned i = 0; i < r.kept_count; ++i) {
        keep(&again, r.kept[i], r.used[i]);
    }
    ok = ok && put_panes(j, &o, &again, EDGES);
    size[2] = o.len - size[0] - size[1];
    for (int i = 0; i < 2; ++i) {
        pane_t *pane = &j->pane[i];
        if (pane->pending) {
            pane->reference = again.poc;
            pane->pending = false;
        } else if (again.poc - pane->reference > POC_SPAN) {
            /* A picture can only be told apart from 65536 others. Minutes without a new one: ask for a keyframe. */
            pane->reference = -1;
            pane->alive = false;
        }
    }
    j->poc = again.poc + 1;
    return ok && !o.full ? o.len : 0;
}
