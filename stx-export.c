/* Pasti .stx export.
 *
 * Each track's revolutions are decoded as one continuous flux stream, so ID
 * and data records that straddle the index pulse are kept. Every ID record
 * is kept whatever its values (protections use odd sector numbers, sizes,
 * track numbers). Reads of the same sector across revolutions are merged:
 *
 *  - a data read with a good CRC wins;
 *  - with none, the sector is flagged CRC and its bytes are a per-byte
 *    majority vote; bits that differ between reads become fuzzy;
 *  - a sector whose read time is >= 3% off the median of its track gets a
 *    per-16-byte timing table (Copylock ST's key sector is ~5% slower than
 *    its neighbours). Comparing with the track, not with nominal, ignores
 *    whole tracks written by a drive running a few percent off speed.
 *
 * Positions and timings are normalised to a 300 rpm (200ms) revolution.
 *
 * The format follows Hatari's reader (src/floppies/stx.c): little-endian
 * except ID CRC and timing values (big-endian); FDC flags: 0x01 variable
 * timing, 0x08 CRC error, 0x10 record not found, 0x20 deleted data,
 * 0x80 fuzzy bits; RNF+CRC together mean the ID field's CRC is bad.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "disk-analysis-log.h"
#include "stx-export.h"

#define NOMINAL_REV_US   200000.0
#define CLUSTER_TOL_US   400.0      /* any two IDs this close are one sector */
#define SAME_ID_TOL_US   2500.0     /* identical IDs this close are one sector */
#define DATA_AFTER_ID    (60 * 16)      /* max MFM cells from ID to its data mark */
#define TIMING_THRESHOLD 0.035
#define MFM_TRACK_BYTES  6250
#define MAX_REVS         32

#define F_TIMING 0x01
#define F_CRC    0x08
#define F_RNF    0x10
#define F_DELETED 0x20
#define F_FUZZY  0x80

/* ------------------------------------------------------------ buffers */

struct buf {
	uint8_t *p;
	size_t   n, cap;
};

static void buf_put(struct buf *b, const void *src, size_t len)
{
	if (b->n + len > b->cap) {
		size_t cap = b->cap ? b->cap : 4096;
		while (cap < b->n + len)
			cap *= 2;
		b->p = realloc(b->p, cap);
		if (b->p == NULL) {
			log_err("out of memory");
			exit(1);
		}
		b->cap = cap;
	}
	memcpy(b->p + b->n, src, len);
	b->n += len;
}

static void put_le16(struct buf *b, uint16_t v) { uint8_t x[2] = { v & 0xff, v >> 8 }; buf_put(b, x, 2); }
static void put_be16(struct buf *b, uint16_t v) { uint8_t x[2] = { v >> 8, v & 0xff }; buf_put(b, x, 2); }
static void put_le32(struct buf *b, uint32_t v)
{
	uint8_t x[4] = { v & 0xff, (v >> 8) & 0xff, (v >> 16) & 0xff, v >> 24 };
	buf_put(b, x, 4);
}
static void put_u8(struct buf *b, uint8_t v) { buf_put(b, &v, 1); }

/* ------------------------------------------------------------ flux -> cells */

struct cells {
	uint8_t *bit;
	double  *t;          /* time (us) at the end of each cell, from the first index */
	uint32_t n;
};

static int flux_to_cells(struct track *tr, uint32_t from, uint32_t to, struct cells *c)
{
	double tick_us = 1e6 / tr->sample_clock;
	uint32_t cap = (to - from) * 4 + 16;
	c->bit = malloc(cap);
	c->t   = malloc(cap * sizeof(double));
	c->n   = 0;
	if (c->bit == NULL || c->t == NULL)
		return -1;

	double cell = 2.0, t = 0.0;
	for (uint32_t i = from; i < to; i++) {
		if (tr->flux_buffer[i].val == 0)   // not a flux: see append_stream()
			continue;
		double dt = tr->flux_buffer[i].val * tick_us;
		int n = (int)lround(dt / cell);
		if (n < 1) n = 1;
		if (n > 4) n = 4;
		cell += (dt / n - cell) * 0.05;
		if (cell < 1.7) cell = 1.7;
		if (cell > 2.3) cell = 2.3;
		for (int k = 0; k < n; k++) {
			t += dt / n;
			c->bit[c->n] = (k == n - 1);
			c->t[c->n]   = t;
			c->n++;
		}
	}
	return 0;
}

static void free_cells(struct cells *c)
{
	free(c->bit);
	free(c->t);
}

/* data byte starting at cell j (clock, data, clock, data, ...) */
static uint8_t byte_at(struct cells *c, uint32_t j)
{
	uint8_t v = 0;
	for (int k = 0; k < 8; k++)
		v = (uint8_t)((v << 1) | c->bit[j + 2 * k + 1]);
	return v;
}

static uint16_t crc16(const uint8_t *d, size_t n, uint16_t crc)
{
	for (size_t i = 0; i < n; i++) {
		crc ^= (uint16_t)(d[i] << 8);
		for (int b = 0; b < 8; b++)
			crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
	}
	return crc;
}

/* ------------------------------------------------------------ records */

struct id_rec {
	int      rev;
	double   t;          /* us since this revolution's index, normalised */
	uint32_t cell;       /* absolute cell of the $FE mark */
	uint8_t  hdr[6];     /* track, side, sector, size, crc hi, crc lo */
	int      crc_ok;
	int      cluster;
};

struct data_rec {
	int      id;         /* index into id_recs */
	uint8_t  mark;
	int      crc_ok;
	uint16_t size;
	uint8_t *data;
	float   *byte_us;    /* normalised */
};

struct track_recs {
	struct id_rec   *ids;
	int              n_ids, cap_ids;
	struct data_rec *datas;
	int              n_datas, cap_datas;
};

static void *grow(void *p, int *cap, int need, size_t elem)
{
	if (need <= *cap)
		return p;
	int c = *cap ? *cap * 2 : 64;
	while (c < need)
		c *= 2;
	p = realloc(p, (size_t)c * elem);
	if (p == NULL) {
		log_err("out of memory");
		exit(1);
	}
	*cap = c;
	return p;
}

static void free_recs(struct track_recs *r)
{
	for (int i = 0; i < r->n_datas; i++) {
		free(r->datas[i].data);
		free(r->datas[i].byte_us);
	}
	free(r->ids);
	free(r->datas);
	memset(r, 0, sizeof(*r));
}

static int find_rev(const double *bounds, int nrev, double t)
{
	for (int k = 0; k < nrev; k++)
		if (t >= bounds[k] && t < bounds[k + 1])
			return k;
	return -1;
}

static void decode_track(struct cells *c, const double *bounds, int nrev, struct track_recs *r)
{
	uint16_t acc = 0;
	int last_id = -1;
	uint32_t i = 0;

	while (i < c->n) {
		acc = (uint16_t)((acc << 1) | c->bit[i]);
		i++;
		if (acc != 0x4489)
			continue;
		acc = 0;
		/* skip the rest of the A1 run */
		for (;;) {
			if (i + 16 > c->n)
				return;
			uint16_t w = 0;
			for (int k = 0; k < 16; k++)
				w = (uint16_t)((w << 1) | c->bit[i + k]);
			if (w != 0x4489)
				break;
			i += 16;
		}
		uint32_t start = i;
		if (start + 16 > c->n)
			return;
		uint8_t mark = byte_at(c, start);
		double  t0   = start ? c->t[start - 1] : 0.0;
		int     rev  = find_rev(bounds, nrev, t0);
		if (rev < 0)
			continue;
		double scale = NOMINAL_REV_US / (bounds[rev + 1] - bounds[rev]);

		if (mark == 0xFE) {
			if (start + 7 * 16 > c->n)
				return;
			uint8_t b[7];
			for (int k = 0; k < 7; k++)
				b[k] = byte_at(c, start + 16 * k);
			uint8_t pre[8] = { 0xA1, 0xA1, 0xA1, b[0], b[1], b[2], b[3], b[4] };
			r->ids = grow(r->ids, &r->cap_ids, r->n_ids + 1, sizeof(*r->ids));
			struct id_rec *id = &r->ids[r->n_ids];
			id->rev  = rev;
			id->t    = (t0 - bounds[rev]) * scale;
			id->cell = start;
			memcpy(id->hdr, b + 1, 6);
			id->crc_ok  = crc16(pre, 8, 0xFFFF) == ((b[5] << 8) | b[6]);
			id->cluster = -1;
			last_id = r->n_ids++;
		}
		else if ((mark == 0xFB || mark == 0xF8) && last_id >= 0 &&
		         start - r->ids[last_id].cell < DATA_AFTER_ID) {
			struct id_rec *id = &r->ids[last_id];
			uint16_t size = (uint16_t)(128 << (id->hdr[3] & 3));
			if (start + (uint32_t)(size + 3) * 16 > c->n) {
				last_id = -1;
				continue;
			}
			double idscale = NOMINAL_REV_US / (bounds[id->rev + 1] - bounds[id->rev]);
			uint8_t *buf = malloc(size + 3);
			float   *us  = malloc(size * sizeof(float));
			for (int k = 0; k < size + 3; k++)
				buf[k] = byte_at(c, start + 16 * k);
			for (int k = 0; k < size; k++) {
				uint32_t j = start + 16 * (k + 1);
				us[k] = (float)((c->t[j + 15] - c->t[j - 1]) * idscale);
			}
			uint16_t crc = crc16((const uint8_t[]){ 0xA1, 0xA1, 0xA1 }, 3, 0xFFFF);
			crc = crc16(buf, size + 1, crc);
			r->datas = grow(r->datas, &r->cap_datas, r->n_datas + 1, sizeof(*r->datas));
			struct data_rec *d = &r->datas[r->n_datas++];
			d->id      = last_id;
			d->mark    = mark;
			d->size    = size;
			d->crc_ok  = crc == ((buf[size + 1] << 8) | buf[size + 2]);
			d->data    = malloc(size);
			memcpy(d->data, buf + 1, size);
			d->byte_us = us;
			free(buf);
			last_id = -1;
		}
		(void)scale;
	}
}

/* ------------------------------------------------------------ merging */

struct cluster {
	double  t;
	uint8_t hdr[4];      /* first ID seen */
	int     n_ids, n_good;
};

struct stx_sector {
	double   t;
	uint8_t  hdr[6];
	uint8_t  flags;
	uint16_t size;
	uint8_t *data;       /* NULL if RNF */
	uint8_t *fuzzy;      /* NULL unless F_FUZZY */
	uint16_t *timing;    /* NULL unless F_TIMING; size/16 entries */
	uint16_t read_time;
	uint16_t bitpos;
	float   *byte_us;    /* timing of the read used, until timing is decided */
	double   total_us;
};

static int cmp_double(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return (x > y) - (x < y);
}

/* Flag sectors whose per-byte read time is off the track's median. */
static void decide_timing(struct stx_sector *secs, int n)
{
	double *v = malloc((n + 1) * sizeof(double));
	int m = 0;
	for (int i = 0; i < n; i++)
		if (secs[i].byte_us)
			v[m++] = secs[i].total_us / secs[i].size;
	if (m == 0) {
		free(v);
		return;
	}
	qsort(v, m, sizeof(double), cmp_double);
	double median = v[m / 2];
	free(v);

	for (int i = 0; i < n; i++) {
		struct stx_sector *s = &secs[i];
		if (!s->byte_us)
			continue;
		if (fabs((s->total_us / s->size) / median - 1.0) >= TIMING_THRESHOLD) {
			s->flags |= F_TIMING;
			s->read_time = (uint16_t)lround(s->total_us);
			s->timing = malloc((s->size / 16) * sizeof(uint16_t));
			for (int blk = 0; blk < s->size / 16; blk++) {
				double cyc = 0;
				for (int j = 0; j < 16; j++)
					cyc += s->byte_us[blk * 16 + j] * 8.0;   /* 8 MHz FDC cycles */
				long t = lround((cyc - 28.0) / 32.0);
				s->timing[blk] = (uint16_t)(t < 0 ? 0 : t > 0xFFFF ? 0xFFFF : t);
			}
		}
		free(s->byte_us);
		s->byte_us = NULL;
	}
}

static int cmp_cluster_t(const void *a, const void *b)
{
	double x = ((const struct stx_sector *)a)->t, y = ((const struct stx_sector *)b)->t;
	return (x > y) - (x < y);
}

static void free_sector(struct stx_sector *s)
{
	free(s->data);
	free(s->fuzzy);
	free(s->timing);
	free(s->byte_us);
}

/* Most common header among the IDs of cluster k (good-CRC ones if any). */
static void pick_header(struct track_recs *r, int k, int want_good, uint8_t out[6])
{
	int best = -1, best_n = 0;
	for (int i = 0; i < r->n_ids; i++) {
		if (r->ids[i].cluster != k || (want_good && !r->ids[i].crc_ok))
			continue;
		int n = 0;
		for (int j = 0; j < r->n_ids; j++)
			if (r->ids[j].cluster == k && (!want_good || r->ids[j].crc_ok) &&
			    memcmp(r->ids[i].hdr, r->ids[j].hdr, 6) == 0)
				n++;
		if (n > best_n) {
			best_n = n;
			best = i;
		}
	}
	memcpy(out, r->ids[best].hdr, 6);
}

static int build_sector(struct track_recs *r, int k, struct cluster *cl, struct stx_sector *s)
{
	memset(s, 0, sizeof(*s));
	s->t = cl->t;
	pick_header(r, k, cl->n_good > 0, s->hdr);
	s->size = (uint16_t)(128 << (s->hdr[3] & 3));
	double b = round(cl->t / 4.0) + 8;          /* just after the $FE, in 4us bits */
	if (b > NOMINAL_REV_US / 4.0 - 1)
		b = NOMINAL_REV_US / 4.0 - 1;
	s->bitpos = (uint16_t)b;

	if (cl->n_good == 0) {
		s->flags = F_RNF | F_CRC;               /* ID CRC error */
		return 0;
	}

	/* data reads belonging to IDs with this header */
	struct data_rec *reads[MAX_REVS * 2];
	int n = 0, ok = -1;
	for (int i = 0; i < r->n_datas && n < MAX_REVS * 2; i++) {
		struct id_rec *id = &r->ids[r->datas[i].id];
		if (id->cluster != k || memcmp(id->hdr, s->hdr, 4) != 0)
			continue;
		if (r->datas[i].crc_ok && ok < 0)
			ok = n;
		reads[n++] = &r->datas[i];
	}
	if (n == 0) {
		s->flags = F_RNF;
		return 0;
	}

	struct data_rec *best = reads[ok >= 0 ? ok : 0];
	s->data = malloc(s->size);
	if (ok >= 0) {
		memcpy(s->data, best->data, s->size);
	}
	else {
		s->flags |= F_CRC;
		for (int i = 0; i < s->size; i++) {          /* per-byte majority */
			int best_c = 0;
			uint8_t v = reads[0]->data[i];
			for (int a = 0; a < n; a++) {
				int c = 0;
				for (int bb = 0; bb < n; bb++)
					c += reads[bb]->data[i] == reads[a]->data[i];
				if (c > best_c) {
					best_c = c;
					v = reads[a]->data[i];
				}
			}
			s->data[i] = v;
		}
		if (n > 1) {
			uint8_t *mask = malloc(s->size);
			int any = 0;
			for (int i = 0; i < s->size; i++) {
				uint8_t m = 0xFF;
				for (int a = 0; a < n; a++)
					m &= (uint8_t)~(reads[a]->data[i] ^ s->data[i]);
				mask[i] = m;
				any |= m != 0xFF;
			}
			if (any) {
				s->fuzzy = mask;
				s->flags |= F_FUZZY;
			}
			else
				free(mask);
		}
	}
	if (best->mark == 0xF8)
		s->flags |= F_DELETED;

	s->byte_us = malloc(s->size * sizeof(float));
	memcpy(s->byte_us, best->byte_us, s->size * sizeof(float));
	for (int i = 0; i < s->size; i++)
		s->total_us += best->byte_us[i];
	return 0;
}

/* Returns the number of sectors (0 = unformatted / unreadable). */
static int merge_track(struct track_recs *r, int nrev, struct stx_sector **out)
{
	struct cluster *cl = calloc(r->n_ids + 1, sizeof(*cl));
	int ncl = 0;
	for (int i = 0; i < r->n_ids; i++) {
		int k;
		for (k = 0; k < ncl; k++) {
			double dt = fabs(cl[k].t - r->ids[i].t);
			if (dt < CLUSTER_TOL_US ||
			    (dt < SAME_ID_TOL_US && memcmp(cl[k].hdr, r->ids[i].hdr, 4) == 0))
				break;
		}
		if (k == ncl) {
			cl[ncl].t = r->ids[i].t;
			memcpy(cl[ncl].hdr, r->ids[i].hdr, 4);
			ncl++;
		}
		r->ids[i].cluster = k;
		cl[k].n_ids++;
		cl[k].n_good += r->ids[i].crc_ok;
	}

	struct stx_sector *secs = calloc(ncl + 1, sizeof(*secs));
	int n = 0;
	int min_seen = nrev / 2 > 2 ? nrev / 2 : 2;
	for (int k = 0; k < ncl; k++) {
		/* a bad ID seen on only one or two revolutions is noise */
		if (cl[k].n_good == 0 && cl[k].n_ids < min_seen)
			continue;
		build_sector(r, k, &cl[k], &secs[n++]);
	}
	qsort(secs, n, sizeof(*secs), cmp_cluster_t);
	decide_timing(secs, n);
	free(cl);
	*out = secs;
	return n;
}

/* ------------------------------------------------------------ output */

static void track_block(struct buf *out, int cyl, int side, struct stx_sector *s, int n)
{
	struct buf descs = { 0 }, fuzzy = { 0 }, data = { 0 }, timing = { 0 };
	for (int i = 0; i < n; i++) {
		put_le32(&descs, (uint32_t)data.n);
		put_le16(&descs, s[i].bitpos);
		put_le16(&descs, s[i].read_time);
		buf_put(&descs, s[i].hdr, 4);
		buf_put(&descs, s[i].hdr + 4, 2);       /* CRC, big-endian as on disk */
		put_u8(&descs, s[i].flags);
		put_u8(&descs, 0);
		if (s[i].data)
			buf_put(&data, s[i].data, s[i].size);
		if (s[i].fuzzy)
			buf_put(&fuzzy, s[i].fuzzy, s[i].size);
		if (s[i].timing && s[i].data)
			for (int b = 0; b < s[i].size / 16; b++)
				put_be16(&timing, s[i].timing[b]);
	}
	if (timing.n) {
		put_le16(&data, 5);
		put_le16(&data, (uint16_t)(timing.n + 4));
		buf_put(&data, timing.p, timing.n);
	}
	uint32_t size = 16 + (uint32_t)(descs.n + fuzzy.n + data.n);
	put_le32(out, size);
	put_le32(out, (uint32_t)fuzzy.n);
	put_le16(out, (uint16_t)n);
	put_le16(out, n ? 0x01 : 0x00);
	put_le16(out, MFM_TRACK_BYTES);
	put_u8(out, (uint8_t)((cyl & 0x7F) | (side << 7)));
	put_u8(out, 0);
	if (descs.n) buf_put(out, descs.p, descs.n);
	if (fuzzy.n) buf_put(out, fuzzy.p, fuzzy.n);
	if (data.n)  buf_put(out, data.p, data.n);
	free(descs.p); free(fuzzy.p); free(data.p); free(timing.p);
}

/* Decode one track from its flux and merge the revolutions. Returns the
 * number of sectors in *out (0 = nothing readable), or -1 on error. */
static int decode_sectors(struct track *tr, struct stx_sector **out)
{
	*out = NULL;
	if (tr->flux_buffer == NULL || tr->indices_idx < 2)
		return 0;
	int nrev = (int)tr->indices_idx - 1;
	if (nrev > MAX_REVS)
		nrev = MAX_REVS;

	/* revolution boundaries, in us from the first index */
	double bounds[MAX_REVS + 1];
	bounds[0] = 0;
	uint32_t from = tr->index[0].stream_pos;
	uint32_t to   = tr->index[nrev].stream_pos;
	if (to > tr->flux_buf_idx)
		to = tr->flux_buf_idx;
	for (int k = 0; k < nrev; k++) {
		uint32_t a = tr->index[k].stream_pos, b = tr->index[k + 1].stream_pos;
		if (b > tr->flux_buf_idx)
			b = tr->flux_buf_idx;
		double t = 0;
		for (uint32_t j = a; j < b; j++)
			t += tr->flux_buffer[j].val;
		bounds[k + 1] = bounds[k] + t * 1e6 / tr->sample_clock;
	}
	/* keep decoding a little past the last index, for straddlers */
	uint32_t tail = to + 2000 < tr->flux_buf_idx ? to + 2000 : tr->flux_buf_idx;

	struct cells c;
	if (flux_to_cells(tr, from, tail, &c) != 0) {
		log_err("out of memory");
		return -1;
	}
	struct track_recs r = { 0 };
	decode_track(&c, bounds, nrev, &r);
	free_cells(&c);

	int n = merge_track(&r, nrev, out);
	free_recs(&r);
	return n;
}

/* Fill the sectors the main decoder left empty from this decoder's reads.
 * Only standard sectors (ID matching the physical cylinder and side, 1..10,
 * 512 bytes) with a good ID and data CRC are used; a sector the main decoder
 * already has is never replaced. Returns the number of sectors filled. */
int fill_missing_sectors(struct disk_streams *disk, struct disk *disk_data)
{
	int filled = 0;
	for (int cyl = 0; cyl < TRACK_MAX; cyl++) {
		for (int side = 0; side < SIDES; side++) {
			struct track *tr = &disk->side[side].t[cyl];
			int want = 0;
			for (int sec = 0; sec < MAX_SECTORS; sec++)
				want |= disk_data->side[side].track[cyl].sector[sec].data.data == NULL;
			if (!want)
				continue;
			struct stx_sector *secs;
			int n = decode_sectors(tr, &secs);
			for (int i = 0; i < n; i++) {
				struct stx_sector *x = &secs[i];
				if (x->data == NULL || (x->flags & (F_CRC | F_RNF)) ||
				    x->hdr[0] != cyl || x->hdr[1] != side ||
				    x->hdr[2] < 1 || x->hdr[2] > MAX_SECTORS || x->hdr[3] != 2)
					continue;
				struct sector *dst = &disk_data->side[side].track[cyl].sector[x->hdr[2] - 1];
				if (dst->data.data != NULL)
					continue;
				uint16_t crc = (uint16_t)(x->hdr[4] << 8 | x->hdr[5]);
				memset(dst, 0, sizeof(*dst));
				dst->pass_count = 1;
				dst->meta.track = x->hdr[0];
				dst->meta.side = x->hdr[1];
				dst->meta.sector_num = x->hdr[2];
				dst->meta.size = x->size;
				dst->meta.calc_crc = dst->meta.disk_crc = crc;
				dst->meta.revolution = UINT32_MAX;
				dst->data.data = x->data;
				dst->data.data_len = x->size;
				x->data = NULL;         /* now owned by disk_data */
				printf("Recovered by flux re-decode: side %d, track %2d, sector %u\n",
				       side, cyl, dst->meta.sector_num);
				filled++;
			}
			for (int i = 0; i < n; i++)
				free_sector(&secs[i]);
			free(secs);
		}
	}
	return filled;
}

/* Rob Northen Copylock ST: a key sector at track 0, side 0, sector 6 whose
 * data starts "Rob Northen Comp", always fails its data CRC and reads a few
 * percent slow; the loader checks it. Prints a "Copy protection:" line and
 * returns 1 if found. */
int detect_protection(struct disk_streams *disk)
{
	static const char sig[] = "Rob Northen Comp";
	struct stx_sector *secs;
	int n = decode_sectors(&disk->side[0].t[0], &secs);
	int found = 0;
	for (int i = 0; i < n && !found; i++) {
		struct stx_sector *x = &secs[i];
		if (x->data == NULL || !(x->flags & F_CRC) || (x->flags & F_RNF) ||
		    x->hdr[0] != 0 || x->hdr[1] != 0 || x->hdr[2] != 6 || x->size < sizeof(sig))
			continue;
		if (memcmp(x->data, sig, sizeof(sig) - 1) != 0)
			continue;
		found = 1;
		printf("Copy protection: Rob Northen Copylock ST key sector: side 0, track 0, sector 6"
		       " (data CRC error by design%s)\n",
		       (x->flags & F_TIMING) ? ", reads slow" : "");
	}
	for (int i = 0; i < n; i++)
		free_sector(&secs[i]);
	free(secs);
	return found;
}

int export_stx(struct disk_streams *disk, const char *path, struct stx_stats *st)
{
	struct buf body = { 0 };
	memset(st, 0, sizeof(*st));

	for (int cyl = 0; cyl < TRACK_MAX; cyl++) {
		for (int side = 0; side < SIDES; side++) {
			struct track *tr = &disk->side[side].t[cyl];
			struct stx_sector *secs;
			int n = decode_sectors(tr, &secs);
			if (n < 0) {
				free(body.p);
				return -1;
			}

			int ghost = cyl >= 80 && n > 0;
			for (int i = 0; i < n && ghost; i++)
				if (secs[i].hdr[0] == cyl)
					ghost = 0;
			if (ghost)
				st->ghost_tracks++;

			if (n > 0 && !ghost) {
				track_block(&body, cyl, side, secs, n);
				st->tracks++;
				for (int i = 0; i < n; i++) {
					struct stx_sector *s = &secs[i];
					st->sectors++;
					st->timed      += !!(s->flags & F_TIMING);
					st->crc_errors += !!(s->flags & F_CRC);
					st->fuzzy      += !!(s->flags & F_FUZZY);
					st->no_data    += (s->flags & F_RNF) && !(s->flags & F_CRC);
					int odd = s->hdr[0] != cyl || s->hdr[1] != side ||
					          s->hdr[2] < 1 || s->hdr[2] > 10 || s->hdr[3] != 2;
					st->odd_ids += odd;
					if (odd || (s->flags & (F_TIMING | F_FUZZY | F_RNF)))
						printf("STX: cyl %02d side %d: ID %u/%u/%u size %u%s%s%s%s%s",
						       cyl, side, s->hdr[0], s->hdr[1], s->hdr[2], s->hdr[3],
						       (s->flags & F_TIMING) ? ", non-standard timing" : "",
						       (s->flags & F_CRC) ? ((s->flags & F_RNF) ? ", ID CRC error" : ", data CRC error") : "",
						       (s->flags & F_FUZZY) ? ", fuzzy bits" : "",
						       ((s->flags & F_RNF) && !(s->flags & F_CRC)) ? ", no data field" : "",
						       (s->flags & F_DELETED) ? ", deleted data" : "");
					if (s->flags & F_TIMING)
						printf(" (%u us, nominal %u)", s->read_time, 32 * s->size);
					if (odd || (s->flags & (F_TIMING | F_FUZZY | F_RNF)))
						printf("\n");
				}
			}
			for (int i = 0; i < n; i++)
				free_sector(&secs[i]);
			free(secs);
		}
	}

	if (st->tracks > 255) {
		log_err("STX: too many tracks (%d)", st->tracks);
		free(body.p);
		return -1;
	}
	struct buf hdr = { 0 };
	buf_put(&hdr, "RSY\0", 4);
	put_le16(&hdr, 3);              /* version */
	put_le16(&hdr, 0x01);           /* imaging tool: "Atari tool" */
	put_le16(&hdr, 0);
	put_u8(&hdr, (uint8_t)st->tracks);
	put_u8(&hdr, 2);                /* revision 2: explicit timing tables */
	put_le32(&hdr, 0);

	FILE *f = fopen(path, "wb");
	if (f == NULL) {
		log_err("Cannot open %s", path);
		free(hdr.p);
		free(body.p);
		return -1;
	}
	int rc = (fwrite(hdr.p, 1, hdr.n, f) != hdr.n ||
	          (body.n && fwrite(body.p, 1, body.n, f) != body.n)) ? -1 : 0;
	if (fclose(f) != 0)
		rc = -1;
	if (rc != 0)
		log_err("Write to %s failed", path);
	free(hdr.p);
	free(body.p);
	return rc;
}
