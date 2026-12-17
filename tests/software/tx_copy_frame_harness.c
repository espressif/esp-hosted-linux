/* The production esp_tx_copy_frame(), esp_rx_frame_sum() and
 * esp_rx_copy_frame() of host/include/esp_frame_csum.h, TX with linear and
 * paged skbs, against a plain copy with both checksums taken afterwards. LINUX_VERSION_CODE picks the
 * page fragment walk (5.11 and later) or the copy-then-sum fallback.
 * test_copy_sum.py passes the header without its #include lines.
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
typedef uint16_t __sum16;
typedef uint32_t __wsum;
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error This harness requires a little-endian host
#endif
#ifndef __always_inline /* glibc defines it in <sys/cdefs.h> */
#define __always_inline inline __attribute__((always_inline))
#endif
#define __force
#define likely(x) (x)
#define unlikely(x) (x)
#include "adapter.h"
#include "esp_copy_sum.h"

static u16 esp_wire_le16_to_cpu(u16 v) { return v; }
static u16 esp_wire_cpu_to_le16(u16 v) { return v; }

#define KERNEL_VERSION(a, b, c) (((a) << 16) + ((b) << 8) + (c))
#define READ_ONCE(x) (x)
#define BIT(n) (1u << (n))
#define BUILD_BUG_ON(c) _Static_assert(!(c), #c)
#define ETH_HLEN 14
#define PAGE_SIZE 4096u
#define CHECKSUM_NONE 0
#define CHECKSUM_PARTIAL 3
#define CSUM_MANGLED_0 ((__sum16)0xffff)
#define MAX_FRAGS 4

static int g_warned;
static int warn_on(int c) { g_warned += !!c; return c; }
#define WARN_ON_ONCE(c) warn_on(!!(c))

struct esp_adapter { u32 capabilities; };
struct page { u8 b[PAGE_SIZE]; };
typedef struct { struct page *page; u32 off, size; } skb_frag_t;
struct skb_shared_info { int nr_frags; skb_frag_t frags[MAX_FRAGS]; };
struct sk_buff {
	u8 *head, *data;
	u32 len, data_len;
	u8 ip_summed;
	u8 cb[48] __attribute__((aligned(8)));
	u16 csum_start, csum_offset;
	struct skb_shared_info sh;
};

static struct skb_shared_info *skb_shinfo(const struct sk_buff *s)
{
	return (struct skb_shared_info *)&s->sh;
}
static u32 skb_headlen(const struct sk_buff *s) { return s->len - s->data_len; }
static bool skb_is_nonlinear(const struct sk_buff *s) { return s->data_len; }
static bool skb_has_frag_list(const struct sk_buff *s) { (void)s; return false; }
static int skb_headroom(const struct sk_buff *s) { return (int)(s->data - s->head); }

static u8 *skb_put(struct sk_buff *s, u32 n)
{
	u8 *tail = s->data + s->len;

	s->len += n;
	return tail;
}

static int skb_copy_bits(const struct sk_buff *s, int off, void *to, int len)
{
	u8 *d = to;
	int i;

	if (off || (u32)len != s->len)
		return -1;
	memcpy(d, s->data, skb_headlen(s));
	d += skb_headlen(s);
	for (i = 0; i < s->sh.nr_frags; i++) {
		memcpy(d, s->sh.frags[i].page->b + s->sh.frags[i].off,
		       s->sh.frags[i].size);
		d += s->sh.frags[i].size;
	}
	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
static u32 min_len(u32 a, u32 b) { return a < b ? a : b; }
static u32 skb_frag_off(const skb_frag_t *f) { return f->off; }
static u32 skb_frag_size(const skb_frag_t *f) { return f->size; }
static void *kmap_local_page(struct page *p) { return p->b; }
#define kunmap_local(va) ((void)(va))
#define skb_frag_foreach_page(f, f_off, f_len, p, p_off, p_len, copied)	\
	for (p = (f)->page + (f_off) / PAGE_SIZE,				\
	     p_off = (f_off) % PAGE_SIZE,					\
	     p_len = min_len(f_len, PAGE_SIZE - p_off), copied = 0;		\
	     copied < (f_len);							\
	     copied += p_len, p++, p_off = 0,					\
	     p_len = min_len((f_len) - copied, PAGE_SIZE))
#endif

/* Kernel checksum helper semantics (include/net/checksum.h). */
static u32 ror32(u32 w, unsigned int s) { return (w >> s) | (w << (32 - s)); }
static __wsum csum_sub(__wsum a, __wsum b)
{
	u32 r = a + ~b;

	return r + (r < a);
}
static __sum16 csum_fold(__wsum s)
{
	s = (s & 0xffff) + (s >> 16);
	s = (s & 0xffff) + (s >> 16);
	return (__sum16)~s;
}
static __wsum csum_partial(const void *buf, int n, __wsum seed)
{
	const u8 *b = buf;
	u64 s = seed;
	int i;

	for (i = 0; i + 1 < n; i += 2)
		s += (u32)b[i] | ((u32)b[i + 1] << 8);
	if (n & 1)
		s += b[n - 1];
	while (s >> 32)
		s = (s & 0xffffffffu) + (s >> 32);
	return (__wsum)s;
}

#include "esp_frame_csum_body.h"

#define FRAME_MAX 1600
static u8 head[64 + FRAME_MAX] __attribute__((aligned(8)));
static struct page pages[MAX_FRAGS][2];
static u8 dst[FRAME_MAX + 8] __attribute__((aligned(8)));
static u8 want[FRAME_MAX + 8] __attribute__((aligned(8)));

static u32 rnd(u32 n) { return (u32)rand() % n; }

/* Spread a frame over the head and up to max_frags page fragments. */
static void build_skb(struct sk_buff *s, const u8 *frame, u32 len, u32 linear,
		      int max_frags)
{
	u32 left = len, take;

	memset(s, 0, sizeof(*s));
	s->head = head;
	s->data = head + 4 + rnd(56); /* any alignment: pushed in place */
	s->len = len;
	take = max_frags ? linear : len;
	memcpy(s->data, frame, take);
	frame += take;
	left -= take;
	while (left) {
		int i = s->sh.nr_frags++;
		skb_frag_t *f = &s->sh.frags[i];

		f->size = i == max_frags - 1 ? left : 1 + rnd(left);
		f->off = rnd(2 * PAGE_SIZE - f->size); /* may cross a page */
		f->page = pages[i];
		memcpy(pages[i][0].b + f->off, frame, f->size);
		s->data_len += f->size;
		frame += f->size;
		left -= f->size;
	}
}

static int tx_frames(void)
{
	static u8 frame[FRAME_MAX];
	const u32 hlen = sizeof(struct esp_payload_header);
	int iter, paged = 0;

	for (iter = 0; iter < 60000; iter++) {
		struct esp_payload_header *h = (void *)frame, *w = (void *)want;
		struct esp_adapter a = {
			.capabilities = rnd(4) ? ESP_CHECKSUM_ENABLED : 0 };
		u32 len = hlen + 60 + rnd(FRAME_MAX - hlen - 60), i;
		u32 pad = rnd(8) ? 0 : 1 + rnd(8), cso = hlen + rnd(40);
		bool wifi = rnd(8), l4 = rnd(4);
		struct sk_buff s;

		for (i = 0; i < len; i++)
			frame[i] = (u8)rand();
		h->if_type = wifi ? ESP_STA_IF : ESP_HCI_IF;
		h->packet_type = PACKET_TYPE_DATA;
		h->offset = hlen;
		h->len = (u16)(len - hlen - pad);
		build_skb(&s, frame, len, hlen + rnd(len - hlen), (int)rnd(MAX_FRAGS + 1));
		paged += !!s.data_len;

		memset(dst, 0xa5, sizeof(dst));
		memset(want, 0xa5, sizeof(want));
		memcpy(want, frame, len);
		if (l4) {
			u16 c;

			s.ip_summed = CHECKSUM_PARTIAL;
			s.csum_offset = rnd(2) ? 6 : 16; /* UDP, TCP */
			s.csum_start = (u16)(skb_headroom(&s) + (int)cso);
			c = csum_fold(csum_partial(want + cso, (int)(len - cso), 0));
			c = c ? c : 0xffff;
			memcpy(want + cso + s.csum_offset, &c, 2);
		}
		if (wifi && a.capabilities) {
			w->checksum = 0;
			w->checksum = compute_checksum(want, (u16)(len - pad));
		}
		esp_tx_copy_frame(&a, dst, &s);
		if (memcmp(dst, want, sizeof(dst))) {
			printf("tx len=%u head=%u frags=%d l4=%d wifi=%d cap=%u pad=%u\n",
			       len, skb_headlen(&s), s.sh.nr_frags, l4, wifi,
			       a.capabilities, pad);
			return 1;
		}
	}
	return g_warned || paged < iter / 4;
}

static int rx_frames(void)
{
	struct esp_payload_header h;
	const u32 full = sizeof(h) + 100;

	memset(&h, 0, sizeof(h));
	h.if_type = ESP_STA_IF;
	h.packet_type = PACKET_TYPE_DATA;
	h.offset = sizeof(h);
	h.len = 100;
	if (!esp_rx_frame_sum(&h, full, head))
		return 1;
	/* Bytes after the frame: the sum would not cover the skb. */
	if (esp_rx_frame_sum(&h, full + 4, head) ||
	    esp_rx_frame_sum(&h, full, head + 1))
		return 1;
	h.packet_type = PACKET_TYPE_EAPOL;
	return esp_rx_frame_sum(&h, full, head);
}

/* A frame copied out of a packed transaction, with both checksums noted. */
static int rx_copies(void)
{
	static u8 frame[FRAME_MAX] __attribute__((aligned(8)));
	struct esp_payload_header *h = (void *)frame;
	const u32 hlen = sizeof(*h);
	int iter;

	for (iter = 0; iter < 20000; iter++) {
		struct esp_adapter a = {
			.capabilities = rnd(4) ? ESP_CHECKSUM_ENABLED : 0 };
		u32 len = hlen + 60 + rnd(FRAME_MAX - hlen - 60), i, flags;
		bool wifi = rnd(8), bad = !rnd(8);
		struct sk_buff s;
		u16 l3;

		for (i = 0; i < len; i++)
			frame[i] = (u8)rand();
		h->if_type = wifi ? ESP_STA_IF : ESP_HCI_IF;
		h->packet_type = PACKET_TYPE_DATA;
		h->offset = hlen;
		h->len = (u16)(len - hlen);
		h->checksum = 0;
		h->checksum = (u16)(compute_checksum(frame, (u16)len) + bad);
		memset(&s, 0, sizeof(s));
		s.head = s.data = dst;
		memset(dst, 0xa5, sizeof(dst));
		memset(want, 0xa5, sizeof(want));
		memcpy(want, frame, len);

		esp_rx_copy_frame(&a, &s, frame, len);
		flags = esp_rx_cb(&s)->flags;
		if (s.len != len || memcmp(dst, want, sizeof(dst)))
			return 1;
		/* A bad transport checksum leaves the usual check to report it. */
		if (!wifi || (a.capabilities && bad)) {
			if (flags)
				return 1;
			continue;
		}
		if (flags != (ESP_RX_CB_L3_CSUM |
			      (a.capabilities ? ESP_RX_CB_CSUM_OK : 0)))
			return 1;
		l3 = csum_fold(csum_partial(frame + hlen + ETH_HLEN,
					    (int)(len - hlen - ETH_HLEN), 0));
		if (csum_fold(esp_rx_cb(&s)->l3_csum) != l3)
			return 1;
	}
	return 0;
}

int main(void)
{
	srand(1);
	if (tx_frames() || rx_frames() || rx_copies()) {
		printf("frame checksum: FAIL\n");
		return 1;
	}
	printf("frame checksum production helpers: PASS\n");
	return 0;
}
