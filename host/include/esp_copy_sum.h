// SPDX-License-Identifier: GPL-2.0-only
#ifndef ESP_COPY_SUM_H
#define ESP_COPY_SUM_H

/*
 * One pass over a frame: copy it (or only read it) and take both checksums
 * the data path needs at once, instead of a copy, a transport checksum pass
 * and an Internet checksum pass over the same bytes.
 *
 * bytes: the transport checksum of compute_checksum(), a plain byte sum.
 * words: an Internet checksum partial taken with the destination's 4-byte
 *        alignment (the source's for esp_sum()): a byte at address a lands
 *        in byte lane a & 3, as if the 32-bit words holding it were summed.
 *        For a frame that starts 2-byte aligned this equals csum_partial()
 *        of the frame, modulo the end-around carry; see esp_copy_sum_wsum().
 */
struct esp_copy_sum {
	u32 bytes;
	u64 words;
};

/* Each 16-bit lane of the pair sum takes at most 64 words without carry. */
#define ESP_COPY_SUM_RUN	64

static __always_inline u32 esp_copy_sum_pairs(u32 w)
{
	return (w & 0x00ff00ffU) + ((w >> 8) & 0x00ff00ffU);
}

static __always_inline void __esp_copy_sum(u8 *d, const u8 *p, size_t len,
					   struct esp_copy_sum *s,
					   const bool store, const bool want_bytes,
					   const bool want_words)
{
	u32 bytes = s->bytes;
	u64 words = s->words;
	/* Lanes follow the destination when copying, else the source. */
	const u8 *lane = store ? d : p;

	while (len && ((unsigned long)lane & 3)) {
		u8 b = *p++;

		if (want_bytes)
			bytes += b;
		if (want_words)
			words += (u32)b << (8 * ((unsigned long)lane & 3));
		if (store)
			*d++ = b;
		lane++;
		len--;
	}
	if (len >= 4) {
		size_t n = len / 4;
		unsigned int k = (unsigned long)p & 3;
		u32 *dw = (u32 *)d;

		len -= n * 4;
		/* Without a store the head loop aligned the source. */
		if (!store || !k) {
			const u32 *sw = (const u32 *)p;

			while (n) {
				unsigned int run = n > ESP_COPY_SUM_RUN ?
						   ESP_COPY_SUM_RUN : n;
				u32 pairs = 0;

				n -= run;
				while (run--) {
					u32 w = *sw++;

					if (store)
						*dw++ = w;
					if (want_bytes)
						pairs += esp_copy_sum_pairs(w);
					if (want_words)
						words += w;
				}
				if (want_bytes)
					bytes += (pairs & 0xffffU) + (pairs >> 16);
			}
			p = (const u8 *)sw;
		} else {
			/*
			 * Only reached when copying to an aligned destination
			 * from a misaligned source: merge aligned source words.
			 * The first and last loads stay inside the aligned
			 * words that hold source bytes, so never cross a page.
			 */
			const u32 *sw = (const u32 *)(p - k);
			unsigned int rs = 8 * k, ls = 32 - rs;
			u32 prev = *sw++;

			p += n * 4;
			while (n) {
				unsigned int run = n > ESP_COPY_SUM_RUN ?
						   ESP_COPY_SUM_RUN : n;
				u32 pairs = 0;

				n -= run;
				while (run--) {
					u32 next = *sw++;
					u32 w = (prev >> rs) | (next << ls);

					prev = next;
					*dw++ = w;
					if (want_bytes)
						pairs += esp_copy_sum_pairs(w);
					if (want_words)
						words += w;
				}
				if (want_bytes)
					bytes += (pairs & 0xffffU) + (pairs >> 16);
			}
		}
		d = (u8 *)dw;
		lane = store ? d : p;
	}
	while (len--) {
		u8 b = *p++;

		if (want_bytes)
			bytes += b;
		if (want_words)
			words += (u32)b << (8 * ((unsigned long)lane & 3));
		if (store)
			*d++ = b;
		lane++;
	}
	s->bytes = bytes;
	s->words = words;
}

/* Copy len bytes and add them to both sums. */
static inline void esp_copy_sum(void *dst, const void *src, size_t len,
				struct esp_copy_sum *s)
{
	__esp_copy_sum(dst, src, len, s, true, true, true);
}

/* Copy len bytes and add them to the byte sum only. */
static inline void esp_copy_sum_bytes(void *dst, const void *src, size_t len,
				      struct esp_copy_sum *s)
{
	__esp_copy_sum(dst, src, len, s, true, true, false);
}

/* Copy len bytes and add them to the word sum only. */
static inline void esp_copy_sum_words(void *dst, const void *src, size_t len,
				      struct esp_copy_sum *s)
{
	__esp_copy_sum(dst, src, len, s, true, false, true);
}

/* Read len bytes and add them to both sums. */
static inline void esp_sum(const void *src, size_t len, struct esp_copy_sum *s)
{
	/* The source decides the lanes, so its words load aligned. */
	__esp_copy_sum(NULL, src, len, s, false, true, true);
}

/* The word sum folded to 32 bits with end-around carry, as a __wsum. */
static inline u32 esp_copy_sum_wsum(const struct esp_copy_sum *s)
{
	u32 hi = s->words >> 32;
	u32 r = (u32)s->words + hi;

	return r + (r < hi);
}

#endif
