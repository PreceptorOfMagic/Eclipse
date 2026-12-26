/*
 * Co-op split-screen: joining two HEVC streams whose encoders know nothing about each other.
 *
 * An encoder may predict from beyond the edge of its picture: the decoder repeats the edge line. Spliced side by side
 * (coop_splice.c), that prediction reads the OTHER PC's pixels instead, and the picture is damaged along the join
 * unless the host was told not to do it. This module needs nothing from the host. Per shown picture it writes three:
 *
 *   R  (hidden)  [second | gap | first]   both panes' slices, unchanged but for their headers
 *   D  (shown)   [first | second | fill]  copies of R without residual; the fill repeats second's last line
 *   R' (hidden)  [second | gap | first]   the same slices again, the gap now holding exact edge copies taken from D
 *
 * R' is the only picture later slices predict from, and in it the lines around a pane (coop_join.c, gaps) are what that
 * pane's own decoder would have seen, so each pane decodes bit-exactly. The motion R' stores is the panes' own too, which
 * temporal motion prediction needs: that is why the slices are decoded twice instead of R being copied.
 *
 * The price is the decoder's: about three pictures decoded per shown one. Pure bitstream work, no I/O and no clock.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

typedef struct coop_join_t coop_join_t;

typedef enum {
    COOP_JOIN_OK = 0,
    COOP_JOIN_BROKEN,       /**< this pane needs a keyframe before it can continue */
    COOP_JOIN_UNSUPPORTED,  /**< these streams cannot be joined this way: see coop_join_reason() */
} coop_join_result_t;

/** @p columns: side by side, otherwise stacked. */
coop_join_t *coop_join_create(bool columns);

void coop_join_destroy(coop_join_t *join);

/** Forget both chains: the next joined picture is a keyframe and needs one from pane 0. */
void coop_join_reset(coop_join_t *join);

/**
 * Hand over one access unit of pane 0 (top or left) or 1. Every picture of a stream must be handed over, in order.
 * @p au is not copied and must stay valid until coop_join_emit().
 */
coop_join_result_t coop_join_put(coop_join_t *join, int pane, const unsigned char *au, size_t len);

/** Both panes have a picture to show. */
bool coop_join_complete(const coop_join_t *join);

/**
 * Write the pictures for whatever was put since the last call. A pane that got nothing keeps its last picture.
 * @p size receives the length of each of the three access units, which follow each other in @p out and MUST be fed to
 * the decoder one at a time. @p show false keeps D hidden as well.
 * @return the bytes written, or 0 when there is nothing to write or @p out is too small.
 */
size_t coop_join_emit(coop_join_t *join, bool show, unsigned char *out, size_t cap, size_t size[3]);

/** The coded size of the joined pictures, known once pane 0's keyframe was accepted. */
bool coop_join_size(const coop_join_t *join, unsigned *width, unsigned *height);

/** Why coop_join_put() refused, or after COOP_JOIN_OK a difference that costs a little exactness. Never NULL. */
const char *coop_join_reason(const coop_join_t *join);
