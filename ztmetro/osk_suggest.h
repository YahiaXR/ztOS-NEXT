#ifndef OSK_SUGGEST_H
#define OSK_SUGGEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OSK_SUGGEST_LANG_EN 0
#define OSK_SUGGEST_LANG_AR 1
#define OSK_SUGGEST_MAX     8
#define OSK_SUGGEST_WORD_SZ 64

#define ZDICT_MAGIC   0x5444495AU /* "ZIDT" LE */
#define ZDICT_VERSION 1U

#define ZEJ_MAGIC     0x314A455AU /* "ZEJ1" LE */
#define ZEJ_VERSION   1U

/* Compact mmap'd Discord-style shortcode -> UTF-8 emoji dictionary */
struct zej_header {
	uint32_t magic;
	uint32_t version;
	uint32_t count;
	uint32_t entries_off;
	uint32_t str_off;
	uint32_t str_size;
};

struct zej_entry {
	uint32_t code_off;
	uint32_t emoji_off;
	uint32_t score;
};

/* On-disk zero-parse binary dictionary format (little-endian, 8-byte aligned sections) */
struct zdict_header {
	uint32_t magic;
	uint32_t version;
	uint32_t lang;
	uint32_t word_count;
	uint32_t words_off;
	uint32_t str_off;
	uint32_t str_size;
	uint32_t bg_idx_off;
	uint32_t bg_data_off;
	uint32_t bg_count;
	uint32_t del_buckets;
	uint32_t del_head_off;
	uint32_t del_post_off;
	uint32_t del_post_count;
	uint32_t starter_off;
	uint32_t starter_count;
};

struct zdict_word {
	uint32_t norm_off;
	uint32_t disp_off;
	uint32_t score;
	uint32_t flags;
};

#define ZDICT_FLAG_CANONICAL   (1U << 0)
#define ZDICT_FLAG_CONTRACTION (1U << 1)
#define ZDICT_FLAG_STARTER     (1U << 2)

#define ZDICT_BG_ID_MASK       0x0003FFFFU
#define ZDICT_BG_WEIGHT_SHIFT  18U

struct osk_suggest_stats {
	uint32_t en_words;
	uint32_t en_bigrams;
	size_t   en_bytes;
	uint32_t ar_words;
	uint32_t ar_bigrams;
	size_t   ar_bytes;
	uint32_t emoji_count;
	size_t   emoji_bytes;
	uint32_t user_unigrams;
	uint32_t user_bigrams;
};

struct osk_suggest_engine;

/* Create/destroy engine. Dict paths may be NULL (gracefully skips missing dicts).
 * user_dict_path is optional; if non-NULL, personal unigrams/bigrams are loaded from
 * and atomically saved to it. */
struct osk_suggest_engine *osk_suggest_create(const char *en_dict_path,
		const char *ar_dict_path, const char *user_dict_path);
bool osk_suggest_load_emoji(struct osk_suggest_engine *eng, const char *emoji_dict_path);
void osk_suggest_destroy(struct osk_suggest_engine *eng);

/* Query up to max_out (<= OSK_SUGGEST_MAX) ranked canonical UTF-8 suggestions.
 * active_word: current word being typed (may be "" or NULL for next-word prediction).
 * prev_word:   previous committed word (may be "" or NULL for sentence starters).
 * lang:        OSK_SUGGEST_LANG_EN or OSK_SUGGEST_LANG_AR.
 * Returns number of suggestions written into out[0..count-1]. */
int osk_suggest_query(struct osk_suggest_engine *eng, int lang,
		const char *prev_word, const char *active_word,
		char out[][OSK_SUGGEST_WORD_SZ], int max_out);

/* Record a word actually committed/accepted by the user into personal adaptive model.
 * prev_word may be NULL or "". Marks personal dict dirty (does not touch disk yet). */
void osk_suggest_learn(struct osk_suggest_engine *eng, int lang,
		const char *prev_word, const char *word);

/* Atomically persist personal adaptive model if dirty (tmp + rename). Returns true on ok/clean. */
bool osk_suggest_flush(struct osk_suggest_engine *eng);

/* Populate stats about loaded dictionaries & personal entries. */
void osk_suggest_get_stats(const struct osk_suggest_engine *eng,
		struct osk_suggest_stats *out);

/* UTF-8 normalization helpers exposed for tests / caller buffer sync. */
size_t osk_normalize_utf8(int lang, const char *in, char *out, size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif /* OSK_SUGGEST_H */
