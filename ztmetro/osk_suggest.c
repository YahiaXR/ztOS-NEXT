#define _POSIX_C_SOURCE 200809L
#include "osk_suggest.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define USER_UNI_MAX 4096
#define USER_BI_MAX  8192
#define CAND_MAX     96
#define PREV_BG_MAX  96
#define MAX_CP_LEN   48
#define SEEN_SIZE    1024 /* power of 2 open-addressing hash for visited word_ids */

struct zdict_map {
	void *base;
	size_t file_size;
	const struct zdict_header *hdr;
	const struct zdict_word *words;
	const char *str_pool;
	const uint32_t *bg_idx;
	const uint32_t *bg_data;
	const uint32_t *del_head;
	const uint32_t *del_post;
	const uint32_t *starters;
	bool loaded;
};

struct user_uni {
	uint8_t lang;
	char norm[OSK_SUGGEST_WORD_SZ];
	char disp[OSK_SUGGEST_WORD_SZ];
	uint32_t count;
};

struct user_bi {
	uint8_t lang;
	char prev_norm[OSK_SUGGEST_WORD_SZ];
	char next_norm[OSK_SUGGEST_WORD_SZ];
	char next_disp[OSK_SUGGEST_WORD_SZ];
	uint32_t count;
};

struct zej_map {
	void *base;
	size_t file_size;
	const struct zej_header *hdr;
	const struct zej_entry *entries;
	const char *str_pool;
	bool loaded;
};

struct osk_suggest_engine {
	struct zdict_map dict[2];
	struct zej_map emoji;
	char *user_path;
	struct user_uni *u_uni;
	size_t u_uni_len, u_uni_cap;
	struct user_bi *u_bi;
	size_t u_bi_len, u_bi_cap;
	bool dirty;
};

struct key_coord {
	uint32_t cp;
	float x, y;
};

/* Exact normalized key coordinates matching ztmetro.c osk_grid_row_cols */
static const struct key_coord EN_KEYS[] = {
	{'q', 0.0f, 0.0f}, {'w', 1.0f, 0.0f}, {'e', 2.0f, 0.0f}, {'r', 3.0f, 0.0f}, {'t', 4.0f, 0.0f},
	{'y', 5.0f, 0.0f}, {'u', 6.0f, 0.0f}, {'i', 7.0f, 0.0f}, {'o', 8.0f, 0.0f}, {'p', 9.0f, 0.0f},
	{'a', 0.5f, 1.0f}, {'s', 1.5f, 1.0f}, {'d', 2.5f, 1.0f}, {'f', 3.5f, 1.0f}, {'g', 4.5f, 1.0f},
	{'h', 5.5f, 1.0f}, {'j', 6.5f, 1.0f}, {'k', 7.5f, 1.0f}, {'l', 8.5f, 1.0f},
	{'z', 1.5f, 2.0f}, {'x', 2.5f, 2.0f}, {'c', 3.5f, 2.0f}, {'v', 4.5f, 2.0f}, {'b', 5.5f, 2.0f},
	{'n', 6.5f, 2.0f}, {'m', 7.5f, 2.0f},
};

static const struct key_coord AR_KEYS[] = {
	/* Row 0 (12 cols): ض ص ث ق ف غ ع ه خ ح ج د */
	{0x0636, 0.0f, 0.0f}, {0x0635, 1.0f, 0.0f}, {0x062B, 2.0f, 0.0f}, {0x0642, 3.0f, 0.0f},
	{0x0641, 4.0f, 0.0f}, {0x063A, 5.0f, 0.0f}, {0x0639, 6.0f, 0.0f}, {0x0647, 7.0f, 0.0f},
	{0x062E, 8.0f, 0.0f}, {0x062D, 9.0f, 0.0f}, {0x062C, 10.0f, 0.0f}, {0x062F, 11.0f, 0.0f},
	/* Row 1 (11 cols centered in 12): ش س ي ب ل ا ت ن م ك ط */
	{0x0634, 0.5f, 1.0f}, {0x0633, 1.5f, 1.0f}, {0x064A, 2.5f, 1.0f}, {0x0628, 3.5f, 1.0f},
	{0x0644, 4.5f, 1.0f}, {0x0627, 5.5f, 1.0f}, {0x062A, 6.5f, 1.0f}, {0x0646, 7.5f, 1.0f},
	{0x0645, 8.5f, 1.0f}, {0x0643, 9.5f, 1.0f}, {0x0637, 10.5f, 1.0f},
	/* Row 2 (10 letters + Backspace(2) = 12 cols): ئ ء ؤ ر لا ى ة و ز ظ */
	{0x0626, 0.0f, 2.0f}, {0x0621, 1.0f, 2.0f}, {0x0624, 2.0f, 2.0f}, {0x0631, 3.0f, 2.0f},
	{0x0649, 5.0f, 2.0f}, {0x0629, 6.0f, 2.0f}, {0x0648, 7.0f, 2.0f}, {0x0632, 8.0f, 2.0f},
	{0x0638, 9.0f, 2.0f},
	/* Normalized aliases */
	{0x0623, 5.5f, 1.0f}, {0x0625, 5.5f, 1.0f}, {0x0622, 5.5f, 1.0f}, {0x0671, 5.5f, 1.0f},
};

/* ---- UTF-8 & normalization helpers --------------------------------------- */

static int utf8_dec(const char *s, uint32_t *cp) {
	const unsigned char *p = (const unsigned char *)s;
	if (!p[0]) return 0;
	if (p[0] < 0x80) { *cp = p[0]; return 1; }
	if ((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
		return 2;
	}
	if ((p[0] & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
		return 3;
	}
	if ((p[0] & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
		*cp = ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
			((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
		return 4;
	}
	*cp = p[0];
	return 1;
}

static int utf8_enc(uint32_t cp, char *out) {
	if (cp < 0x80) {
		out[0] = (char)cp;
		return 1;
	} else if (cp < 0x800) {
		out[0] = (char)(0xC0 | (cp >> 6));
		out[1] = (char)(0x80 | (cp & 0x3F));
		return 2;
	} else if (cp < 0x10000) {
		out[0] = (char)(0xE0 | (cp >> 12));
		out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
		out[2] = (char)(0x80 | (cp & 0x3F));
		return 3;
	} else if (cp < 0x110000) {
		out[0] = (char)(0xF0 | (cp >> 18));
		out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
		out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
		out[3] = (char)(0x80 | (cp & 0x3F));
		return 4;
	}
	return 0;
}

static int utf8_to_cps(const char *s, uint32_t *cps, int max_cps) {
	int n = 0;
	const char *p = s;
	while (*p && n < max_cps) {
		uint32_t cp = 0;
		int len = utf8_dec(p, &cp);
		if (len <= 0) break;
		cps[n++] = cp;
		p += len;
	}
	return n;
}

size_t osk_normalize_utf8(int lang, const char *in, char *out, size_t out_sz) {
	if (!out || out_sz == 0) return 0;
	out[0] = '\0';
	if (!in || !in[0]) return 0;

	size_t pos = 0;
	const char *p = in;
	while (*p) {
		uint32_t cp = 0;
		int len = utf8_dec(p, &cp);
		if (len <= 0) break;
		p += len;

		if (lang == OSK_SUGGEST_LANG_AR) {
			/* Strip Arabic harakat/diacritics & tatweel */
			if ((cp >= 0x064B && cp <= 0x065F) || cp == 0x0670 || cp == 0x0640)
				continue;
			/* Normalize Alef variants, ta marbuta, alef maqsura */
			if (cp == 0x0623 || cp == 0x0625 || cp == 0x0622 || cp == 0x0671) cp = 0x0627;
			else if (cp == 0x0629) cp = 0x0647;
			else if (cp == 0x0649) cp = 0x064A;
			else if (cp >= 'A' && cp <= 'Z') cp += 32;
		} else {
			/* English: lowercase & strip apostrophes for contraction matching */
			if (cp == '\'' || cp == 0x2019) continue;
			if (cp >= 'A' && cp <= 'Z') cp += 32;
		}

		char tmp[4];
		int elen = utf8_enc(cp, tmp);
		if (elen <= 0 || pos + (size_t)elen >= out_sz) break;
		memcpy(out + pos, tmp, (size_t)elen);
		pos += (size_t)elen;
	}
	out[pos] = '\0';
	return pos;
}

static uint32_t fnv1a_32(const char *s, size_t len) {
	uint32_t h = 2166136261U;
	for (size_t i = 0; i < len; i++) {
		h ^= (unsigned char)s[i];
		h *= 16777619U;
	}
	return h;
}

static bool key_xy(int lang, uint32_t cp, float *x, float *y) {
	const struct key_coord *tbl = (lang == OSK_SUGGEST_LANG_AR) ? AR_KEYS : EN_KEYS;
	size_t n = (lang == OSK_SUGGEST_LANG_AR)
		? (sizeof(AR_KEYS) / sizeof(AR_KEYS[0]))
		: (sizeof(EN_KEYS) / sizeof(EN_KEYS[0]));
	for (size_t i = 0; i < n; i++) {
		if (tbl[i].cp == cp) {
			*x = tbl[i].x;
			*y = tbl[i].y;
			return true;
		}
	}
	return false;
}

/* Spatial Euclidean distance in key units (0..~10). */
static float key_dist(int lang, uint32_t a, uint32_t b) {
	if (a == b) return 0.0f;
	float ax, ay, bx, by;
	if (!key_xy(lang, a, &ax, &ay) || !key_xy(lang, b, &bx, &by))
		return 2.5f;
	float dx = ax - bx, dy = ay - by;
	return sqrtf(dx * dx + dy * dy);
}

/* Exact Damerau-Levenshtein (optimal string alignment) distance + spatial sub cost.
 * Returns raw edit distance (0, 1, 2, or 99 if > 2). Writes spatial cost in *wdist. */
static int spatial_dl_dist(int lang, const uint32_t *a, int na,
		const uint32_t *b, int nb, float *wdist, bool *is_transp) {
	*is_transp = false;
	int diff = na - nb;
	if (diff < 0) diff = -diff;
	if (diff > 2) { *wdist = 99.0f; return 99; }
	if (na == 0) { *wdist = (float)nb; return nb; }
	if (nb == 0) { *wdist = (float)na; return na; }
	if (na > 31 || nb > 31) { *wdist = 99.0f; return 99; }

	/* Fast exact / 1-transposition / 1-edit checks */
	if (na == nb) {
		int diffs[3], nd = 0;
		for (int i = 0; i < na; i++) {
			if (a[i] != b[i]) {
				if (nd < 3) diffs[nd] = i;
				nd++;
			}
		}
		if (nd == 0) { *wdist = 0.0f; return 0; }
		if (nd == 1) {
			float kd = key_dist(lang, a[diffs[0]], b[diffs[0]]);
			*wdist = 0.55f + (kd > 3.0f ? 3.0f : kd) * 0.35f;
			return 1;
		}
		if (nd == 2 && diffs[1] == diffs[0] + 1 &&
				a[diffs[0]] == b[diffs[1]] && a[diffs[1]] == b[diffs[0]]) {
			*wdist = 0.65f;
			*is_transp = true;
			return 1;
		}
		if (nd == 2) {
			float k0 = key_dist(lang, a[diffs[0]], b[diffs[0]]);
			float k1 = key_dist(lang, a[diffs[1]], b[diffs[1]]);
			if (k0 > 3.0f) k0 = 3.0f;
			if (k1 > 3.0f) k1 = 3.0f;
			*wdist = 1.1f + (k0 + k1) * 0.35f;
			return 2;
		}
	}

	int dp[32][32];
	float wdp[32][32];
	for (int i = 0; i <= na; i++) { dp[i][0] = i; wdp[i][0] = (float)i * 0.95f; }
	for (int j = 0; j <= nb; j++) { dp[0][j] = j; wdp[0][j] = (float)j * 0.90f; }

	for (int i = 1; i <= na; i++) {
		int row_min = 99;
		for (int j = 1; j <= nb; j++) {
			int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
			float wsub = 0.0f;
			if (cost) {
				float kd = key_dist(lang, a[i - 1], b[j - 1]);
				if (kd > 3.0f) kd = 3.0f;
				wsub = 0.55f + kd * 0.35f;
			}
			int v = dp[i - 1][j - 1] + cost;
			float wv = wdp[i - 1][j - 1] + wsub;

			int vdel = dp[i - 1][j] + 1;
			float wdel = wdp[i - 1][j] + 0.95f;
			if (vdel < v || (vdel == v && wdel < wv)) { v = vdel; wv = wdel; }

			int vins = dp[i][j - 1] + 1;
			float wins = wdp[i][j - 1] + 0.90f;
			if (vins < v || (vins == v && wins < wv)) { v = vins; wv = wins; }

			if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) {
				int vt = dp[i - 2][j - 2] + 1;
				float wt = wdp[i - 2][j - 2] + 0.65f;
				if (vt < v || (vt == v && wt < wv)) { v = vt; wv = wt; }
			}
			dp[i][j] = v;
			wdp[i][j] = wv;
			if (v < row_min) row_min = v;
		}
		if (row_min > 2) { *wdist = 99.0f; return 99; }
	}
	*wdist = wdp[na][nb];
	return dp[na][nb];
}

/* ---- Dictionary mmap loading --------------------------------------------- */

static void zdict_close(struct zdict_map *d) {
	if (d->base && d->base != MAP_FAILED && d->file_size > 0) {
		munmap(d->base, d->file_size);
	}
	memset(d, 0, sizeof(*d));
}

static bool zdict_open(struct zdict_map *d, const char *path) {
	memset(d, 0, sizeof(*d));
	if (!path || !path[0]) return false;
	int fd = open(path, O_RDONLY);
	if (fd < 0) return false;
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(struct zdict_header)) {
		close(fd);
		return false;
	}
	size_t fsz = (size_t)st.st_size;
	void *p = mmap(NULL, fsz, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED) return false;

	const struct zdict_header *h = (const struct zdict_header *)p;
	if (h->magic != ZDICT_MAGIC || h->version != ZDICT_VERSION || h->word_count == 0) {
		munmap(p, fsz);
		return false;
	}
	/* Bounds validate every section */
	if ((size_t)h->words_off + (size_t)h->word_count * sizeof(struct zdict_word) > fsz ||
		(size_t)h->str_off + (size_t)h->str_size > fsz ||
		(size_t)h->bg_idx_off + ((size_t)h->word_count + 1) * sizeof(uint32_t) > fsz ||
		(size_t)h->bg_data_off + (size_t)h->bg_count * sizeof(uint32_t) > fsz ||
		(h->del_buckets > 0 && (size_t)h->del_head_off + ((size_t)h->del_buckets + 1) * sizeof(uint32_t) > fsz) ||
		(size_t)h->del_post_off + (size_t)h->del_post_count * sizeof(uint32_t) > fsz ||
		(size_t)h->starter_off + (size_t)h->starter_count * sizeof(uint32_t) > fsz) {
		munmap(p, fsz);
		return false;
	}

	const unsigned char *base = (const unsigned char *)p;
	d->base = p;
	d->file_size = fsz;
	d->hdr = h;
	d->words = (const struct zdict_word *)(base + h->words_off);
	d->str_pool = (const char *)(base + h->str_off);
	d->bg_idx = (const uint32_t *)(base + h->bg_idx_off);
	d->bg_data = (const uint32_t *)(base + h->bg_data_off);
	d->del_head = h->del_buckets ? (const uint32_t *)(base + h->del_head_off) : NULL;
	d->del_post = h->del_post_count ? (const uint32_t *)(base + h->del_post_off) : NULL;
	d->starters = h->starter_count ? (const uint32_t *)(base + h->starter_off) : NULL;
	d->loaded = true;
	return true;
}

static inline const char *zdict_norm(const struct zdict_map *d, uint32_t id) {
	return d->str_pool + d->words[id].norm_off;
}

static inline const char *zdict_disp(const struct zdict_map *d, uint32_t id) {
	return d->str_pool + d->words[id].disp_off;
}

/* Lower bound for exact string or prefix in sorted words[] */
static uint32_t zdict_lower_bound(const struct zdict_map *d, const char *key) {
	uint32_t lo = 0, hi = d->hdr->word_count;
	while (lo < hi) {
		uint32_t mid = lo + ((hi - lo) >> 1);
		if (strcmp(zdict_norm(d, mid), key) < 0) lo = mid + 1;
		else hi = mid;
	}
	return lo;
}

/* Find range [lo, hi) of exact normalized key matches */
static void zdict_exact_range(const struct zdict_map *d, const char *key,
		uint32_t *out_lo, uint32_t *out_hi) {
	uint32_t lo = zdict_lower_bound(d, key);
	uint32_t hi = lo;
	while (hi < d->hdr->word_count && strcmp(zdict_norm(d, hi), key) == 0)
		hi++;
	*out_lo = lo;
	*out_hi = hi;
}

/* ---- Personal adaptive user dictionary ----------------------------------- */

static void mkdir_p_parent(const char *path) {
	char buf[512];
	size_t n = strlen(path);
	if (n == 0 || n >= sizeof(buf)) return;
	memcpy(buf, path, n + 1);
	for (char *p = buf + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(buf, 0755);
			*p = '/';
		}
	}
}

static void user_uni_add(struct osk_suggest_engine *eng, int lang,
		const char *norm, const char *disp, uint32_t add_count) {
	if (!norm || !norm[0] || !disp || !disp[0]) return;
	for (size_t i = 0; i < eng->u_uni_len; i++) {
		if (eng->u_uni[i].lang == lang && strcmp(eng->u_uni[i].norm, norm) == 0 &&
				strcmp(eng->u_uni[i].disp, disp) == 0) {
			if (eng->u_uni[i].count < 1000000U) eng->u_uni[i].count += add_count;
			return;
		}
	}
	size_t idx = eng->u_uni_len;
	if (idx >= USER_UNI_MAX) {
		/* Replace lowest count entry */
		size_t min_i = 0;
		for (size_t i = 1; i < eng->u_uni_len; i++) {
			if (eng->u_uni[i].count < eng->u_uni[min_i].count) min_i = i;
		}
		idx = min_i;
	} else {
		if (eng->u_uni_len == eng->u_uni_cap) {
			size_t ncap = eng->u_uni_cap ? eng->u_uni_cap * 2 : 128;
			if (ncap > USER_UNI_MAX) ncap = USER_UNI_MAX;
			struct user_uni *nw = realloc(eng->u_uni, ncap * sizeof(*nw));
			if (!nw) return;
			eng->u_uni = nw;
			eng->u_uni_cap = ncap;
		}
		eng->u_uni_len++;
	}
	eng->u_uni[idx].lang = (uint8_t)lang;
	snprintf(eng->u_uni[idx].norm, OSK_SUGGEST_WORD_SZ, "%s", norm);
	snprintf(eng->u_uni[idx].disp, OSK_SUGGEST_WORD_SZ, "%s", disp);
	eng->u_uni[idx].count = add_count;
}

static void user_bi_add(struct osk_suggest_engine *eng, int lang,
		const char *prev_norm, const char *next_norm, const char *next_disp,
		uint32_t add_count) {
	if (!prev_norm || !prev_norm[0] || !next_norm || !next_norm[0] || !next_disp || !next_disp[0])
		return;
	for (size_t i = 0; i < eng->u_bi_len; i++) {
		if (eng->u_bi[i].lang == lang &&
				strcmp(eng->u_bi[i].prev_norm, prev_norm) == 0 &&
				strcmp(eng->u_bi[i].next_norm, next_norm) == 0) {
			if (eng->u_bi[i].count < 1000000U) eng->u_bi[i].count += add_count;
			snprintf(eng->u_bi[i].next_disp, OSK_SUGGEST_WORD_SZ, "%s", next_disp);
			return;
		}
	}
	size_t idx = eng->u_bi_len;
	if (idx >= USER_BI_MAX) {
		size_t min_i = 0;
		for (size_t i = 1; i < eng->u_bi_len; i++) {
			if (eng->u_bi[i].count < eng->u_bi[min_i].count) min_i = i;
		}
		idx = min_i;
	} else {
		if (eng->u_bi_len == eng->u_bi_cap) {
			size_t ncap = eng->u_bi_cap ? eng->u_bi_cap * 2 : 128;
			if (ncap > USER_BI_MAX) ncap = USER_BI_MAX;
			struct user_bi *nw = realloc(eng->u_bi, ncap * sizeof(*nw));
			if (!nw) return;
			eng->u_bi = nw;
			eng->u_bi_cap = ncap;
		}
		eng->u_bi_len++;
	}
	eng->u_bi[idx].lang = (uint8_t)lang;
	snprintf(eng->u_bi[idx].prev_norm, OSK_SUGGEST_WORD_SZ, "%s", prev_norm);
	snprintf(eng->u_bi[idx].next_norm, OSK_SUGGEST_WORD_SZ, "%s", next_norm);
	snprintf(eng->u_bi[idx].next_disp, OSK_SUGGEST_WORD_SZ, "%s", next_disp);
	eng->u_bi[idx].count = add_count;
}

static uint32_t user_uni_count(const struct osk_suggest_engine *eng, int lang, const char *norm) {
	uint32_t best = 0;
	for (size_t i = 0; i < eng->u_uni_len; i++) {
		if (eng->u_uni[i].lang == lang && strcmp(eng->u_uni[i].norm, norm) == 0 &&
				eng->u_uni[i].count > best) {
			best = eng->u_uni[i].count;
		}
	}
	return best;
}

static uint32_t user_bi_count(const struct osk_suggest_engine *eng, int lang,
		const char *prev_norm, const char *next_norm) {
	if (!prev_norm || !prev_norm[0]) return 0;
	for (size_t i = 0; i < eng->u_bi_len; i++) {
		if (eng->u_bi[i].lang == lang &&
				strcmp(eng->u_bi[i].prev_norm, prev_norm) == 0 &&
				strcmp(eng->u_bi[i].next_norm, next_norm) == 0) {
			return eng->u_bi[i].count;
		}
	}
	return 0;
}

static void user_dict_load(struct osk_suggest_engine *eng) {
	if (!eng->user_path || !eng->user_path[0]) return;
	FILE *f = fopen(eng->user_path, "r");
	if (!f) return;
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		size_t len = strlen(line);
		while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
		if (len < 3) continue;
		char *cols[6] = {0};
		int nc = 0;
		char *p = line;
		while (nc < 6) {
			cols[nc++] = p;
			char *tab = strchr(p, '\t');
			if (!tab) break;
			*tab = '\0';
			p = tab + 1;
		}
		if (cols[0][0] == 'U' && nc >= 5) {
			int lang = atoi(cols[1]);
			uint32_t cnt = (uint32_t)strtoul(cols[4], NULL, 10);
			if ((lang == 0 || lang == 1) && cnt > 0)
				user_uni_add(eng, lang, cols[2], cols[3], cnt);
		} else if (cols[0][0] == 'B' && nc >= 6) {
			int lang = atoi(cols[1]);
			uint32_t cnt = (uint32_t)strtoul(cols[5], NULL, 10);
			if ((lang == 0 || lang == 1) && cnt > 0)
				user_bi_add(eng, lang, cols[2], cols[3], cols[4], cnt);
		}
	}
	fclose(f);
}

bool osk_suggest_flush(struct osk_suggest_engine *eng) {
	if (!eng || !eng->dirty || !eng->user_path || !eng->user_path[0]) return true;
	mkdir_p_parent(eng->user_path);
	char tmp[600];
	snprintf(tmp, sizeof(tmp), "%s.tmp", eng->user_path);
	FILE *f = fopen(tmp, "w");
	if (!f) return false;
	for (size_t i = 0; i < eng->u_uni_len; i++) {
		fprintf(f, "U\t%u\t%s\t%s\t%u\n",
			eng->u_uni[i].lang, eng->u_uni[i].norm, eng->u_uni[i].disp, eng->u_uni[i].count);
	}
	for (size_t i = 0; i < eng->u_bi_len; i++) {
		fprintf(f, "B\t%u\t%s\t%s\t%s\t%u\n",
			eng->u_bi[i].lang, eng->u_bi[i].prev_norm, eng->u_bi[i].next_norm,
			eng->u_bi[i].next_disp, eng->u_bi[i].count);
	}
	int ok = (fflush(f) == 0);
	if (ok) ok = (fsync(fileno(f)) == 0);
	if (fclose(f) != 0) ok = 0;
	if (!ok || rename(tmp, eng->user_path) != 0) {
		unlink(tmp);
		return false;
	}
	eng->dirty = false;
	return true;
}

void osk_suggest_learn(struct osk_suggest_engine *eng, int lang,
		const char *prev_word, const char *word) {
	if (!eng || (lang != OSK_SUGGEST_LANG_EN && lang != OSK_SUGGEST_LANG_AR) || !word || !word[0])
		return;
	char norm[OSK_SUGGEST_WORD_SZ];
	if (osk_normalize_utf8(lang, word, norm, sizeof(norm)) == 0) return;

	/* Reject words containing tabs/newlines */
	char disp[OSK_SUGGEST_WORD_SZ];
	size_t di = 0;
	for (const char *p = word; *p && di + 1 < sizeof(disp); p++) {
		if (*p == '\t' || *p == '\n' || *p == '\r') continue;
		disp[di++] = *p;
	}
	disp[di] = '\0';
	if (!di) return;

	user_uni_add(eng, lang, norm, disp, 1);
	if (prev_word && prev_word[0]) {
		char pnorm[OSK_SUGGEST_WORD_SZ];
		if (osk_normalize_utf8(lang, prev_word, pnorm, sizeof(pnorm)) > 0) {
			user_bi_add(eng, lang, pnorm, norm, disp, 1);
		}
	}
	eng->dirty = true;
}

/* ---- Candidate ranking & query engine ------------------------------------ */

struct cand {
	char disp[OSK_SUGGEST_WORD_SZ];
	char norm[OSK_SUGGEST_WORD_SZ];
	int64_t score;
	uint32_t word_id; /* UINT32_MAX for user-only word */
	bool exact;
};

struct prev_bg_entry {
	uint32_t next_id;
	uint32_t weight;
};

static int load_prev_bigrams(const struct zdict_map *d, const char *prev_norm,
		struct prev_bg_entry *out, int max_out) {
	if (!d->loaded || !prev_norm || !prev_norm[0]) return 0;
	uint32_t lo, hi;
	zdict_exact_range(d, prev_norm, &lo, &hi);
	int n = 0;
	for (uint32_t wid = lo; wid < hi && n < max_out; wid++) {
		uint32_t b0 = d->bg_idx[wid];
		uint32_t b1 = d->bg_idx[wid + 1];
		for (uint32_t bi = b0; bi < b1 && n < max_out; bi++) {
			uint32_t packed = d->bg_data[bi];
			uint32_t nid = packed & ZDICT_BG_ID_MASK;
			uint32_t w = packed >> ZDICT_BG_WEIGHT_SHIFT;
			if (nid >= d->hdr->word_count) continue;
			bool dup = false;
			for (int k = 0; k < n; k++) {
				if (out[k].next_id == nid) {
					if (w > out[k].weight) out[k].weight = w;
					dup = true;
					break;
				}
			}
			if (!dup) {
				out[n].next_id = nid;
				out[n].weight = w;
				n++;
			}
		}
	}
	return n;
}

static uint32_t prev_bg_lookup(const struct prev_bg_entry *bg, int n_bg, uint32_t wid) {
	if (wid == UINT32_MAX) return 0;
	for (int i = 0; i < n_bg; i++) {
		if (bg[i].next_id == wid) return bg[i].weight;
	}
	return 0;
}

static void cand_push(struct cand *cands, int *n_cands, const char *disp, const char *norm,
		uint32_t word_id, int64_t score, bool exact) {
	if (!disp || !disp[0]) return;
	for (int i = 0; i < *n_cands; i++) {
		if (strcmp(cands[i].disp, disp) == 0) {
			if (score > cands[i].score) {
				cands[i].score = score;
				cands[i].exact = exact || cands[i].exact;
			}
			return;
		}
	}
	if (*n_cands < CAND_MAX) {
		struct cand *c = &cands[(*n_cands)++];
		snprintf(c->disp, OSK_SUGGEST_WORD_SZ, "%s", disp);
		snprintf(c->norm, OSK_SUGGEST_WORD_SZ, "%s", norm ? norm : "");
		c->score = score;
		c->word_id = word_id;
		c->exact = exact;
		return;
	}
	/* Evict lowest */
	int min_i = 0;
	for (int i = 1; i < CAND_MAX; i++) {
		if (cands[i].score < cands[min_i].score) min_i = i;
	}
	if (score > cands[min_i].score) {
		struct cand *c = &cands[min_i];
		snprintf(c->disp, OSK_SUGGEST_WORD_SZ, "%s", disp);
		snprintf(c->norm, OSK_SUGGEST_WORD_SZ, "%s", norm ? norm : "");
		c->score = score;
		c->word_id = word_id;
		c->exact = exact;
	}
}

static int cand_cmp(const void *pa, const void *pb) {
	const struct cand *a = (const struct cand *)pa;
	const struct cand *b = (const struct cand *)pb;
	if (a->score > b->score) return -1;
	if (a->score < b->score) return 1;
	return 0;
}

static void apply_en_case(const char *raw_query, char *disp) {
	if (!raw_query || !raw_query[0] || !disp[0]) return;
	/* Never lowercase canonical "I", "I'm", "I'll", "I've", "I'd" */
	if (disp[0] == 'I' && (disp[1] == '\0' || disp[1] == '\'')) return;
	bool has_upper = false, has_lower = false;
	for (const char *p = raw_query; *p; p++) {
		if (*p >= 'A' && *p <= 'Z') has_upper = true;
		else if (*p >= 'a' && *p <= 'z') has_lower = true;
	}
	if (has_upper && !has_lower && strlen(raw_query) >= 2) {
		for (char *p = disp; *p; p++) {
			if (*p >= 'a' && *p <= 'z') *p = (char)(*p - 32);
		}
	} else if (raw_query[0] >= 'A' && raw_query[0] <= 'Z') {
		if (disp[0] >= 'a' && disp[0] <= 'z') disp[0] = (char)(disp[0] - 32);
	}
}

static inline bool seen_insert(uint32_t *seen, uint32_t wid) {
	uint32_t k = wid + 1U;
	uint32_t h = (k * 2654435761U) & (SEEN_SIZE - 1);
	for (int i = 0; i < 8; i++) {
		uint32_t idx = (h + (uint32_t)i) & (SEEN_SIZE - 1);
		if (seen[idx] == k) return false;
		if (seen[idx] == 0) { seen[idx] = k; return true; }
	}
	return true;
}

static inline int utf8_cp_count_fast(const char *s) {
	int n = 0;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if ((*p & 0xC0) != 0x80) n++;
	}
	return n;
}

static int64_t cand_min_score(const struct cand *cands, int n_cands, int *out_idx) {
	int min_i = 0;
	int64_t min_s = cands[0].score;
	for (int i = 1; i < n_cands; i++) {
		if (cands[i].score < min_s) { min_s = cands[i].score; min_i = i; }
	}
	if (out_idx) *out_idx = min_i;
	return min_s;
}

static inline void safe_copy_word(char dst[OSK_SUGGEST_WORD_SZ], const char *src) {
	size_t n = strlen(src);
	if (n >= OSK_SUGGEST_WORD_SZ) n = OSK_SUGGEST_WORD_SZ - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static void score_and_add_dict_word(struct osk_suggest_engine *eng, const struct zdict_map *d,
		int lang, const char *q_norm, size_t q_len, const uint32_t *q_cps, int q_cp_len,
		const char *prev_norm, const struct prev_bg_entry *prev_bg, int n_prev_bg,
		uint32_t wid, int hint_kind, uint32_t *seen, struct cand *cands, int *n_cands,
		int64_t *min_score_cache) {
	if (!seen_insert(seen, wid)) return;
	const struct zdict_word *w = &d->words[wid];
	/* Fast upper-bound prune when candidate pool is full (huge speedup for short prefixes) */
	if (*n_cands == CAND_MAX && eng->u_uni_len == 0 && eng->u_bi_len == 0 && n_prev_bg == 0) {
		int64_t ub = (int64_t)w->score + 290000;
		if (ub <= *min_score_cache) return;
	}
	const char *cnorm = d->str_pool + w->norm_off;
	const char *cdisp = d->str_pool + w->disp_off;
	int64_t s = (int64_t)w->score;
	bool exact = false;

	if (strcmp(cnorm, q_norm) == 0) {
		exact = true;
		s += 260000;
		if (w->flags & ZDICT_FLAG_CANONICAL) s += 12000;
		if (w->flags & ZDICT_FLAG_CONTRACTION) s += 15000;
	} else if (hint_kind != 2 && strncmp(cnorm, q_norm, q_len) == 0) {
		int c_cp_len = utf8_cp_count_fast(cnorm);
		int extra = c_cp_len - q_cp_len;
		if (extra < 0) extra = 0;
		s += 230000 - (int64_t)(extra > 10 ? 10 : extra) * 16000;
		if (q_cp_len >= 2 && extra == 1) s += 32000;
	} else {
		uint32_t ccps[MAX_CP_LEN];
		int c_cp_len = utf8_to_cps(cnorm, ccps, MAX_CP_LEN);
		float wdist = 99.0f;
		bool is_transp = false;
		int dist = spatial_dl_dist(lang, q_cps, q_cp_len, ccps, c_cp_len, &wdist, &is_transp);
		if (dist > 2 || wdist > 2.35f) return;
		if (dist == 1) {
			if (is_transp) {
				s += 240000; /* teh->the, wrold->world, becuase->because */
			} else if (c_cp_len > q_cp_len) {
				s += 205000; /* helo->hello (missing 1 char) */
			} else if (c_cp_len < q_cp_len) {
				s += 195000; /* helllo->hello (extra 1 char) */
			} else {
				/* 1-char substitution heavily weighted by keyboard proximity */
				s += 210000 - (int64_t)(wdist * 90000.0f);
			}
		} else {
			if (q_cp_len < 3) return;
			s += 155000 - (int64_t)(wdist * 95000.0f);
		}
	}

	if (n_prev_bg > 0) {
		uint32_t bw = prev_bg_lookup(prev_bg, n_prev_bg, wid);
		if (bw > 0) s += (int64_t)bw * 10;
	}
	if (eng->u_uni_len > 0) {
		uint32_t uc = user_uni_count(eng, lang, cnorm);
		if (uc > 0) s += (int64_t)(uc > 50 ? 50 : uc) * 9000;
	}
	if (eng->u_bi_len > 0) {
		uint32_t ubc = user_bi_count(eng, lang, prev_norm, cnorm);
		if (ubc > 0) s += (int64_t)(ubc > 30 ? 30 : ubc) * 20000;
	}

	if (*n_cands == CAND_MAX && s <= *min_score_cache) return;
	cand_push(cands, n_cands, cdisp, cnorm, wid, s, exact);
	if (*n_cands == CAND_MAX) *min_score_cache = cand_min_score(cands, *n_cands, NULL);
}

static void probe_del_bucket(struct osk_suggest_engine *eng, const struct zdict_map *d,
		int lang, const char *del_key, size_t del_len,
		const char *q_norm, size_t q_len, const uint32_t *q_cps, int q_cp_len,
		const char *prev_norm, const struct prev_bg_entry *prev_bg, int n_prev_bg,
		uint32_t *seen, struct cand *cands, int *n_cands, int64_t *min_score_cache,
		int max_post) {
	if (!d->del_head || !d->del_post || d->hdr->del_buckets == 0) return;
	uint32_t mask = d->hdr->del_buckets - 1;
	uint32_t b = fnv1a_32(del_key, del_len) & mask;
	uint32_t p0 = d->del_head[b];
	uint32_t p1 = d->del_head[b + 1];
	if (p1 > p0 + (uint32_t)max_post) p1 = p0 + (uint32_t)max_post;
	for (uint32_t p = p0; p < p1; p++) {
		uint32_t wid = d->del_post[p];
		if (wid >= d->hdr->word_count) continue;
		score_and_add_dict_word(eng, d, lang, q_norm, q_len, q_cps, q_cp_len,
			prev_norm, prev_bg, n_prev_bg, wid, 2, seen, cands, n_cands, min_score_cache);
	}
}

static int encode_cps_utf8(const uint32_t *cps, int n, char *out, size_t out_sz) {
	size_t pos = 0;
	for (int i = 0; i < n; i++) {
		char tmp[4];
		int elen = utf8_enc(cps[i], tmp);
		if (elen <= 0 || pos + (size_t)elen >= out_sz) break;
		memcpy(out + pos, tmp, (size_t)elen);
		pos += (size_t)elen;
	}
	out[pos] = '\0';
	return (int)pos;
}

/* ---- Emoji dictionary (mmap'd ZEJ1) -------------------------------------- */

static void zej_close(struct zej_map *em) {
	if (em->base && em->base != MAP_FAILED)
		munmap(em->base, em->file_size);
	memset(em, 0, sizeof(*em));
}

static bool zej_open(struct zej_map *em, const char *path) {
	memset(em, 0, sizeof(*em));
	if (!path || !path[0]) return false;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return false;
	struct stat st;
	if (fstat(fd, &st) < 0 || (size_t)st.st_size < sizeof(struct zej_header)) {
		close(fd);
		return false;
	}
	size_t sz = (size_t)st.st_size;
	void *base = mmap(NULL, sz, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (base == MAP_FAILED) return false;
	const struct zej_header *h = base;
	if (h->magic != ZEJ_MAGIC || h->version != ZEJ_VERSION ||
			(size_t)h->entries_off + (size_t)h->count * sizeof(struct zej_entry) > sz ||
			(size_t)h->str_off + (size_t)h->str_size > sz) {
		munmap(base, sz);
		return false;
	}
	em->base = base;
	em->file_size = sz;
	em->hdr = h;
	em->entries = (const struct zej_entry *)((const char *)base + h->entries_off);
	em->str_pool = (const char *)base + h->str_off;
	em->loaded = true;
	return true;
}

static uint32_t zej_lower_bound(const struct zej_map *em, const char *key) {
	uint32_t lo = 0, hi = em->hdr->count;
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;
		const char *c = em->str_pool + em->entries[mid].code_off;
		if (strcmp(c, key) < 0) lo = mid + 1;
		else hi = mid;
	}
	return lo;
}

struct emoji_cand {
	const char *emoji;
	uint32_t score;
};

static int emoji_cand_cmp(const void *a, const void *b) {
	const struct emoji_cand *ea = a, *eb = b;
	if (eb->score != ea->score) return eb->score > ea->score ? 1 : -1;
	return 0;
}

static void emoji_cand_add(struct emoji_cand *arr, int *n, int cap,
		const char *emoji, uint32_t score) {
	for (int i = 0; i < *n; i++) {
		if (strcmp(arr[i].emoji, emoji) == 0) {
			if (score > arr[i].score) arr[i].score = score;
			return;
		}
	}
	if (*n < cap) {
		arr[*n].emoji = emoji;
		arr[*n].score = score;
		(*n)++;
		return;
	}
	int min_i = 0;
	for (int i = 1; i < *n; i++) {
		if (arr[i].score < arr[min_i].score) min_i = i;
	}
	if (score > arr[min_i].score) {
		arr[min_i].emoji = emoji;
		arr[min_i].score = score;
	}
}

static bool is_emoji_query_ascii(const char *s, char *out, size_t out_sz) {
	size_t n = 0;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		unsigned char c = *p;
		if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
				c == '_' || c == '+' || c == '-'))
			return false;
		if (n + 1 >= out_sz) return false;
		out[n++] = (char)c;
	}
	out[n] = '\0';
	return n > 0;
}

static int emoji_lookup(const struct zej_map *em, const char *raw_query,
		bool colon_mode, char out[][OSK_SUGGEST_WORD_SZ], int max_out) {
	if (!em || !em->loaded || max_out <= 0) return 0;
	static const char *const TOP_DEFAULTS[] = {
		"\xF0\x9F\x92\x80", /* skull */
		"\xF0\x9F\x94\xA5", /* fire */
		"\xF0\x9F\x98\xAD", /* sob */
		"\xF0\x9F\x98\x82", /* joy */
		"\xE2\x9D\xA4\xEF\xB8\x8F", /* heart */
		"\xF0\x9F\x91\x8D", /* thumbsup */
		"\xF0\x9F\x91\x80", /* eyes */
		"\xF0\x9F\x92\xAF", /* 100 */
	};
	if (colon_mode && (!raw_query || !raw_query[0])) {
		int k = max_out < 8 ? max_out : 8;
		for (int i = 0; i < k; i++) safe_copy_word(out[i], TOP_DEFAULTS[i]);
		return k;
	}
	char q[64];
	if (!raw_query || !is_emoji_query_ascii(raw_query, q, sizeof(q))) return 0;
	size_t qlen = strlen(q);
	if (!colon_mode && qlen < 2) return 0;

	struct emoji_cand ec[32];
	int nec = 0;

	/* Exact + prefix matches via sorted binary search */
	uint32_t lb = zej_lower_bound(em, q);
	uint32_t scanned = 0;
	for (uint32_t i = lb; i < em->hdr->count && scanned < 256U; i++, scanned++) {
		const char *code = em->str_pool + em->entries[i].code_off;
		if (strncmp(code, q, qlen) != 0) break;
		const char *emoji = em->str_pool + em->entries[i].emoji_off;
		uint32_t sc = em->entries[i].score;
		if (strcmp(code, q) == 0) {
			sc += 100000U;
		} else if (!colon_mode) {
			/* In bare-word mode, only show prefix emoji matches when query is >= 4 chars
			 * (or numeric/symbol shortcode like +1) to avoid noisy strip clutter. */
			if (qlen < 4) continue;
			size_t clen = strlen(code);
			uint32_t extra = (uint32_t)(clen > qlen ? clen - qlen : 0);
			sc = sc > extra * 250U ? sc - extra * 250U : 1;
		}
		emoji_cand_add(ec, &nec, 32, emoji, sc);
	}

	/* In colon mode, substring fallback if prefix gave fewer than 3 hits (e.g. :laugh, :rose) */
	if (colon_mode && nec < 3 && qlen >= 3) {
		for (uint32_t i = 0; i < em->hdr->count; i++) {
			const char *code = em->str_pool + em->entries[i].code_off;
			if (strstr(code, q)) {
				const char *emoji = em->str_pool + em->entries[i].emoji_off;
				emoji_cand_add(ec, &nec, 32, emoji, em->entries[i].score);
			}
		}
	}

	if (nec == 0) return 0;
	qsort(ec, (size_t)nec, sizeof(ec[0]), emoji_cand_cmp);
	int n_out = nec < max_out ? nec : max_out;
	for (int i = 0; i < n_out; i++) safe_copy_word(out[i], ec[i].emoji);
	return n_out;
}

int osk_suggest_query(struct osk_suggest_engine *eng, int lang,
		const char *prev_word, const char *active_word,
		char out[][OSK_SUGGEST_WORD_SZ], int max_out) {
	if (!eng || !out || max_out <= 0) return 0;
	if (max_out > OSK_SUGGEST_MAX) max_out = OSK_SUGGEST_MAX;
	if (lang != OSK_SUGGEST_LANG_EN && lang != OSK_SUGGEST_LANG_AR)
		lang = OSK_SUGGEST_LANG_EN;

	/* Discord colon-prefixed emoji mode (e.g. ":", ":skull", ":fire", ":thumbsup") */
	if (active_word && active_word[0] == ':') {
		return emoji_lookup(&eng->emoji, active_word + 1, true, out, max_out);
	}

	const struct zdict_map *d = &eng->dict[lang];
	char prev_norm[OSK_SUGGEST_WORD_SZ] = "";
	if (prev_word && prev_word[0])
		osk_normalize_utf8(lang, prev_word, prev_norm, sizeof(prev_norm));

	struct prev_bg_entry prev_bg[PREV_BG_MAX];
	int n_prev_bg = load_prev_bigrams(d, prev_norm, prev_bg, PREV_BG_MAX);

	struct cand cands[CAND_MAX];
	int n_cands = 0;

	char q_norm[OSK_SUGGEST_WORD_SZ] = "";
	size_t q_len = (active_word && active_word[0])
		? osk_normalize_utf8(lang, active_word, q_norm, sizeof(q_norm)) : 0;

	/* ---- Case 1: Empty active word -> Next-word prediction ---- */
	if (q_len == 0) {
		if (prev_norm[0]) {
			/* Personal bigrams highest priority */
			for (size_t i = 0; i < eng->u_bi_len; i++) {
				if (eng->u_bi[i].lang == lang &&
						strcmp(eng->u_bi[i].prev_norm, prev_norm) == 0) {
					int64_t sc = 1500000 + (int64_t)(eng->u_bi[i].count > 100 ? 100 : eng->u_bi[i].count) * 15000;
					cand_push(cands, &n_cands, eng->u_bi[i].next_disp,
						eng->u_bi[i].next_norm, UINT32_MAX, sc, false);
				}
			}
			/* Base dict bigrams */
			for (int i = 0; i < n_prev_bg && d->loaded; i++) {
				uint32_t nid = prev_bg[i].next_id;
				int64_t sc = 900000 + (int64_t)prev_bg[i].weight * 35 + (int64_t)(d->words[nid].score / 10);
				cand_push(cands, &n_cands, zdict_disp(d, nid), zdict_norm(d, nid), nid, sc, false);
			}
		}
		/* Sentence starters / fallback fill */
		if (d->loaded && d->starters) {
			for (uint32_t i = 0; i < d->hdr->starter_count && i < 32; i++) {
				uint32_t sid = d->starters[i];
				if (sid >= d->hdr->word_count) continue;
				int64_t sc = 500000 - (int64_t)i * 15000;
				cand_push(cands, &n_cands, zdict_disp(d, sid), zdict_norm(d, sid), sid, sc, false);
			}
		}
		if (n_cands < max_out) {
			static const char *const FALLBACK_EN[] = {"I", "The", "How", "Yes", "Thanks", "Hey", "What", "We"};
			static const char *const FALLBACK_AR[] = {"مرحبا", "أنا", "كيف", "الله", "شكرا", "لا", "نعم", "إن"};
			const char *const *fb = (lang == OSK_SUGGEST_LANG_AR) ? FALLBACK_AR : FALLBACK_EN;
			for (int i = 0; i < 8; i++) {
				cand_push(cands, &n_cands, fb[i], "", UINT32_MAX, 100000 - i * 1000, false);
			}
		}
		qsort(cands, (size_t)n_cands, sizeof(cands[0]), cand_cmp);
		int out_n = n_cands < max_out ? n_cands : max_out;
		for (int i = 0; i < out_n; i++) {
			safe_copy_word(out[i], cands[i].disp);
		}
		return out_n;
	}

	/* ---- Case 2: Active word -> Exact + Prefix + Typo + Context ---- */
	uint32_t q_cps[MAX_CP_LEN];
	int q_cp_len = utf8_to_cps(q_norm, q_cps, MAX_CP_LEN);
	uint32_t seen[SEEN_SIZE];
	memset(seen, 0, sizeof(seen));
	int64_t min_score_cache = -1;

	if (d->loaded) {
		uint32_t lb = zdict_lower_bound(d, q_norm);
		/* 2a. Exact normalized matches + Prefix range scan (fast score-pruned) */
		uint32_t scan_limit = (q_cp_len <= 1) ? 4500U : 1800U;
		uint32_t scanned = 0;
		for (uint32_t wid = lb; wid < d->hdr->word_count && scanned < scan_limit; wid++, scanned++) {
			const char *cnorm = zdict_norm(d, wid);
			if (strncmp(cnorm, q_norm, q_len) != 0) break;
			if (scanned > 64 && n_cands == CAND_MAX && d->words[wid].score < 420000U) continue;
			score_and_add_dict_word(eng, d, lang, q_norm, q_len, q_cps, q_cp_len,
				prev_norm, prev_bg, n_prev_bg, wid, 0, seen, cands, &n_cands, &min_score_cache);
		}

		/* 2b. Adjacent transpositions (exact binary search — 100% recall!) */
		if (q_cp_len >= 2 && q_cp_len <= 24) {
			uint32_t tmp_cps[MAX_CP_LEN];
			memcpy(tmp_cps, q_cps, (size_t)q_cp_len * sizeof(uint32_t));
			for (int i = 0; i + 1 < q_cp_len; i++) {
				if (tmp_cps[i] == tmp_cps[i + 1]) continue;
				uint32_t t = tmp_cps[i];
				tmp_cps[i] = tmp_cps[i + 1];
				tmp_cps[i + 1] = t;
				char swapped[OSK_SUGGEST_WORD_SZ];
				encode_cps_utf8(tmp_cps, q_cp_len, swapped, sizeof(swapped));
				uint32_t lo, hi;
				zdict_exact_range(d, swapped, &lo, &hi);
				for (uint32_t wid = lo; wid < hi; wid++) {
					score_and_add_dict_word(eng, d, lang, q_norm, q_len, q_cps, q_cp_len,
						prev_norm, prev_bg, n_prev_bg, wid, 2, seen, cands, &n_cands, &min_score_cache);
				}
				tmp_cps[i + 1] = tmp_cps[i];
				tmp_cps[i] = t;
			}
		}

		/* 2c. 1-char deletion of query:
		 *  - catches extra typed char (helllo -> hello) via exact lookup
		 *  - catches 1-char substitution/transposition via SymSpell del index */
		if (q_cp_len >= 2 && q_cp_len <= 16) {
			uint32_t del_cps[MAX_CP_LEN];
			for (int skip = 0; skip < q_cp_len; skip++) {
				int dn = 0;
				for (int j = 0; j < q_cp_len; j++) {
					if (j != skip) del_cps[dn++] = q_cps[j];
				}
				char del_str[OSK_SUGGEST_WORD_SZ];
				int dlen = encode_cps_utf8(del_cps, dn, del_str, sizeof(del_str));
				if (dlen <= 0) continue;
				uint32_t lo, hi;
				zdict_exact_range(d, del_str, &lo, &hi);
				for (uint32_t wid = lo; wid < hi; wid++) {
					score_and_add_dict_word(eng, d, lang, q_norm, q_len, q_cps, q_cp_len,
						prev_norm, prev_bg, n_prev_bg, wid, 2, seen, cands, &n_cands, &min_score_cache);
				}
				probe_del_bucket(eng, d, lang, del_str, (size_t)dlen,
					q_norm, q_len, q_cps, q_cp_len, prev_norm, prev_bg, n_prev_bg,
					seen, cands, &n_cands, &min_score_cache, 10);
			}
		}

		/* 2d. Direct SymSpell lookup of q_norm itself (missing 1 char: helo -> hello) */
		if (q_cp_len >= 2 && q_cp_len <= 22) {
			probe_del_bucket(eng, d, lang, q_norm, q_len,
				q_norm, q_len, q_cps, q_cp_len, prev_norm, prev_bg, n_prev_bg,
				seen, cands, &n_cands, &min_score_cache, 18);
		}

		/* 2e. Short-query prefix-minus-1 fallback (e.g. Arabic احن -> احنا / أحمد) */
		if (q_cp_len >= 3 && q_cp_len <= 6) {
			char pshort[OSK_SUGGEST_WORD_SZ];
			encode_cps_utf8(q_cps, q_cp_len - 1, pshort, sizeof(pshort));
			size_t pslen = strlen(pshort);
			if (pslen > 0) {
				uint32_t plb = zdict_lower_bound(d, pshort);
				uint32_t sc = 0;
				for (uint32_t wid = plb; wid < d->hdr->word_count && sc < 320U; wid++, sc++) {
					const char *cnorm = zdict_norm(d, wid);
					if (strncmp(cnorm, pshort, pslen) != 0) break;
					if (d->words[wid].score < 420000U) continue;
					score_and_add_dict_word(eng, d, lang, q_norm, q_len, q_cps, q_cp_len,
						prev_norm, prev_bg, n_prev_bg, wid, 2, seen, cands, &n_cands, &min_score_cache);
				}
			}
		}
	}

	/* 2f. Personal user unigrams (prefix or exact — includes custom words not in base dict) */
	for (size_t i = 0; i < eng->u_uni_len; i++) {
		if (eng->u_uni[i].lang != lang) continue;
		const char *un = eng->u_uni[i].norm;
		if (strcmp(un, q_norm) == 0) {
			int64_t sc = 1280000 + (int64_t)(eng->u_uni[i].count > 50 ? 50 : eng->u_uni[i].count) * 12000;
			cand_push(cands, &n_cands, eng->u_uni[i].disp, un, UINT32_MAX, sc, true);
		} else if (strncmp(un, q_norm, q_len) == 0) {
			int64_t sc = 1100000 + (int64_t)(eng->u_uni[i].count > 50 ? 50 : eng->u_uni[i].count) * 10000;
			uint32_t ubc = user_bi_count(eng, lang, prev_norm, un);
			if (ubc > 0) sc += (int64_t)(ubc > 30 ? 30 : ubc) * 20000;
			cand_push(cands, &n_cands, eng->u_uni[i].disp, un, UINT32_MAX, sc, false);
		}
	}

	/* Sort & emit top max_out unique suggestions */
	qsort(cands, (size_t)n_cands, sizeof(cands[0]), cand_cmp);
	int out_n = 0;
	for (int i = 0; i < n_cands && out_n < max_out; i++) {
		char buf[OSK_SUGGEST_WORD_SZ];
		safe_copy_word(buf, cands[i].disp);
		if (lang == OSK_SUGGEST_LANG_EN) apply_en_case(active_word, buf);
		bool dup = false;
		for (int j = 0; j < out_n; j++) {
			if (strcmp(out[j], buf) == 0) { dup = true; break; }
		}
		if (!dup) safe_copy_word(out[out_n++], buf);
	}

	/* Bare-word Discord emoji suggestions merged right into the top strip */
	if (lang == OSK_SUGGEST_LANG_EN && active_word && active_word[0] && eng->emoji.loaded) {
		char emojis[3][OSK_SUGGEST_WORD_SZ];
		int ne = emoji_lookup(&eng->emoji, active_word, false, emojis, 3);
		if (ne > 0) {
			bool sym_only = (strchr(active_word, '_') != NULL ||
				strchr(active_word, '+') != NULL ||
				strchr(active_word, '-') != NULL ||
				(active_word[0] >= '0' && active_word[0] <= '9'));
			char merged[OSK_SUGGEST_MAX][OSK_SUGGEST_WORD_SZ];
			int mn = 0;
			if (sym_only || out_n == 0) {
				for (int i = 0; i < ne && mn < max_out; i++)
					safe_copy_word(merged[mn++], emojis[i]);
				for (int i = 0; i < out_n && mn < max_out; i++)
					safe_copy_word(merged[mn++], out[i]);
			} else {
				/* Keep slot 0 as top word prediction, place emoji chip(s) at slot 1.. */
				safe_copy_word(merged[mn++], out[0]);
				for (int i = 0; i < ne && mn < max_out; i++)
					safe_copy_word(merged[mn++], emojis[i]);
				for (int i = 1; i < out_n && mn < max_out; i++)
					safe_copy_word(merged[mn++], out[i]);
			}
			for (int i = 0; i < mn; i++) safe_copy_word(out[i], merged[i]);
			out_n = mn;
		}
	}
	return out_n;
}

/* ---- Lifecycle & stats --------------------------------------------------- */

struct osk_suggest_engine *osk_suggest_create(const char *en_dict_path,
		const char *ar_dict_path, const char *user_dict_path) {
	struct osk_suggest_engine *eng = calloc(1, sizeof(*eng));
	if (!eng) return NULL;
	zdict_open(&eng->dict[OSK_SUGGEST_LANG_EN], en_dict_path);
	zdict_open(&eng->dict[OSK_SUGGEST_LANG_AR], ar_dict_path);
	if (user_dict_path && user_dict_path[0]) {
		eng->user_path = strdup(user_dict_path);
		user_dict_load(eng);
	}
	return eng;
}

bool osk_suggest_load_emoji(struct osk_suggest_engine *eng, const char *emoji_dict_path) {
	if (!eng) return false;
	zej_close(&eng->emoji);
	return zej_open(&eng->emoji, emoji_dict_path);
}

void osk_suggest_destroy(struct osk_suggest_engine *eng) {
	if (!eng) return;
	if (eng->dirty) osk_suggest_flush(eng);
	zdict_close(&eng->dict[0]);
	zdict_close(&eng->dict[1]);
	zej_close(&eng->emoji);
	free(eng->user_path);
	free(eng->u_uni);
	free(eng->u_bi);
	free(eng);
}

void osk_suggest_get_stats(const struct osk_suggest_engine *eng,
		struct osk_suggest_stats *out) {
	if (!out) return;
	memset(out, 0, sizeof(*out));
	if (!eng) return;
	if (eng->dict[0].loaded) {
		out->en_words = eng->dict[0].hdr->word_count;
		out->en_bigrams = eng->dict[0].hdr->bg_count;
		out->en_bytes = eng->dict[0].file_size;
	}
	if (eng->dict[1].loaded) {
		out->ar_words = eng->dict[1].hdr->word_count;
		out->ar_bigrams = eng->dict[1].hdr->bg_count;
		out->ar_bytes = eng->dict[1].file_size;
	}
	if (eng->emoji.loaded) {
		out->emoji_count = eng->emoji.hdr->count;
		out->emoji_bytes = eng->emoji.file_size;
	}
	out->user_unigrams = (uint32_t)eng->u_uni_len;
	out->user_bigrams = (uint32_t)eng->u_bi_len;
}
