/* The production host/include/esp_copy_sum.h against independent references:
 * the transport checksum of adapter.h compute_checksum(), RFC 1071 for the
 * Internet checksum, and the partial-checksum algebra esp_frame_csum.h uses
 * (L4 checksum on TX, CHECKSUM_COMPLETE on RX). Little-endian hosts only.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error This copy/sum harness requires a little-endian host
#endif
#ifndef __always_inline /* glibc defines it in <sys/cdefs.h> */
#define __always_inline inline __attribute__((always_inline))
#endif
#include "adapter.h"
#include "esp_copy_sum.h"

/* Kernel checksum helper semantics (include/net/checksum.h). */
static u32 ror32(u32 w, unsigned int s) { return (w >> s) | (w << (32 - s)); }
static u32 csum_add(u32 a, u32 b) { u32 r = a + b; return r + (r < b); }
static u32 csum_sub(u32 a, u32 b) { return csum_add(a, ~b); }
static u32 csum_shift(u32 s, size_t off) { return (off & 1) ? ror32(s, 8) : s; }
static u16 csum_fold(u32 s)
{
	s = (s & 0xffff) + (s >> 16);
	s = (s & 0xffff) + (s >> 16);
	return (u16)~s;
}

/* csum_partial(): little-endian 16-bit words from an even buffer start. */
static u32 csum_partial_ref(const u8 *b, size_t n)
{
	u64 s = 0;
	size_t i;

	for (i = 0; i + 1 < n; i += 2)
		s += (u32)b[i] | ((u32)b[i + 1] << 8);
	if (n & 1)
		s += b[n - 1];
	while (s >> 32)
		s = (s & 0xffffffffu) + (s >> 32);
	return (u32)s;
}

/* RFC 1071 in network order: the two checksum bytes as sent. */
static void rfc1071(const u8 *b, size_t n, u8 out[2])
{
	u32 s = 0;
	size_t i;

	for (i = 0; i + 1 < n; i += 2)
		s += ((u32)b[i] << 8) | b[i + 1];
	if (n & 1)
		s += (u32)b[n - 1] << 8;
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	s = ~s & 0xffff;
	out[0] = (u8)(s >> 8);
	out[1] = (u8)s;
}

static u16 fold16(u64 s)
{
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	return (u16)s;
}

/* Words of byte i at address parity a: the 16-bit word sum reference. */
static u64 word_ref(const u8 *b, size_t n, size_t parity)
{
	u64 s = 0;
	size_t i;

	for (i = 0; i < n; i++)
		s += ((parity + i) & 1) ? (u32)b[i] << 8 : b[i];
	return s;
}

static u8 src[5000] __attribute__((aligned(8)));
static u8 dst[5000] __attribute__((aligned(8)));
static u8 ref[5000] __attribute__((aligned(8)));

int main(void)
{
	unsigned long fails = 0;
	int iter;

	srand(1);
	for (iter = 0; iter < 30000; iter++) {
		size_t so = (size_t)(rand() % 8), dof = (size_t)(rand() % 8);
		size_t len = (size_t)(rand() % 2000), i;
		struct esp_copy_sum cs = { 0 }, cb = { 0 }, cw = { 0 }, ss = { 0 };
		struct esp_copy_sum f = { 0 };
		u16 bref;

		for (i = 0; i < len + 16; i++)
			src[i] = (u8)rand();
		memset(dst, 0xa5, sizeof(dst));
		memset(ref, 0xa5, sizeof(ref));
		memcpy(ref + dof, src + so, len);
		bref = compute_checksum(src + so, (uint16_t)len);

		esp_copy_sum(dst + dof, src + so, len, &cs);
		if (memcmp(dst, ref, sizeof(dst)) || (u16)cs.bytes != bref ||
		    fold16(esp_copy_sum_wsum(&cs)) !=
		    fold16(word_ref(src + so, len, dof))) {
			fails++;
			printf("copy_sum so=%zu do=%zu len=%zu\n", so, dof, len);
		}
		esp_copy_sum_bytes(dst + dof, src + so, len, &cb);
		if (memcmp(dst, ref, sizeof(dst)) || (u16)cb.bytes != bref) {
			fails++;
			printf("copy_sum_bytes so=%zu do=%zu len=%zu\n", so, dof, len);
		}
		memset(dst, 0xa5, sizeof(dst));
		esp_copy_sum_words(dst + dof, src + so, len, &cw);
		if (memcmp(dst, ref, sizeof(dst)) || cw.bytes ||
		    fold16(esp_copy_sum_wsum(&cw)) !=
		    fold16(word_ref(src + so, len, dof))) {
			fails++;
			printf("copy_sum_words so=%zu do=%zu len=%zu\n", so, dof, len);
		}
		/* Read only: lanes follow the source. */
		esp_sum(src + so, len, &ss);
		if ((u16)ss.bytes != bref ||
		    fold16(esp_copy_sum_wsum(&ss)) !=
		    fold16(word_ref(src + so, len, so))) {
			fails++;
			printf("sum so=%zu len=%zu\n", so, len);
		}
		/* A frame copied to an aligned start: the checksum of its bytes
		 * from P on, from the whole-frame partial and a prefix partial. */
		if (len >= 2) {
			size_t p = (size_t)rand() % len;
			u8 want[2], got[2];
			u16 v;
			bool zero;

			esp_copy_sum(dst + 64, src + so, len, &f);
			v = csum_fold(csum_shift(csum_sub(esp_copy_sum_wsum(&f),
					csum_partial_ref(dst + 64, p)), p));
			rfc1071(dst + 64 + p, len - p, want);
			got[0] = (u8)v;
			got[1] = (u8)(v >> 8);
			/* 0x0000 and 0xffff are both one's-complement zero. */
			zero = (v == 0 || v == 0xffff) && want[0] == want[1] &&
			       (want[0] == 0 || want[0] == 0xff);
			if (!zero && memcmp(got, want, 2)) {
				fails++;
				printf("algebra len=%zu p=%zu\n", len, p);
			}
		}
		if (fails > 10)
			break;
	}
	if (fails) {
		printf("copy/sum: FAIL (%lu)\n", fails);
		return 1;
	}
	printf("copy/sum production helper: PASS\n");
	return 0;
}
