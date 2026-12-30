/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Reads and copies a flattened device tree and sets what a bootloader sets in /chosen.
 * For trees that may be damaged. No hardware: a host test builds it too.
 */
#include "fdtedit.h"

#define FDT_MAGIC       0xd00dfeedU
#define FDT_HEADER      40
#define FDT_BEGIN_NODE  1U
#define FDT_END_NODE    2U
#define FDT_PROP        3U
#define FDT_NOP         4U
#define FDT_END         9U
#define DEPTH_MAX       63              /* fdt.c takes no more */

static uint32_t
be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static size_t
len(const char *s)
{
	size_t n = 0;
	while (s[n]) {
		n++;
	}
	return n;
}

static bool
same(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

/* The tree's structure block, one token at a time. */
struct walk {
	const uint8_t *blob;
	uint32_t at, end;               /* offsets in blob */
	uint32_t strings, strings_size;
	uint32_t token, start;          /* the token read last, and where it starts */
	const char *name;               /* of a node or property */
	const uint8_t *val;
	uint32_t vlen;
};

/* The length of the string at off, which must end before end; -1 if it doesn't. */
static int64_t
string_in(const uint8_t *blob, uint32_t off, uint32_t end)
{
	for (uint32_t i = off; i < end; i++) {
		if (!blob[i]) {
			return i - off;
		}
	}
	return -1;
}

static bool
walk_start(struct walk *w, const uint8_t *blob)
{
	uint32_t total = be32(blob + 4);
	*w = (struct walk){ .blob = blob, .at = be32(blob + 8), .strings = be32(blob + 12),
	    .strings_size = be32(blob + 32), .end = 0 };
	uint32_t size = be32(blob + 36);
	if (w->at % 4 || w->at > total || size > total - w->at || w->strings > total ||
	    w->strings_size > total - w->strings) {
		return false;
	}
	w->end = w->at + size;
	return true;
}

/* The next token, but for FDT_NOP. False if the tree is damaged. */
static bool
walk_next(struct walk *w)
{
	do {
		if (w->end - w->at < 4) {
			return false;
		}
		w->start = w->at;
		w->token = be32(w->blob + w->at);
		w->at += 4;
	} while (w->token == FDT_NOP);
	if (w->token == FDT_BEGIN_NODE) {
		int64_t n = string_in(w->blob, w->at, w->end);
		if (n < 0) {
			return false;
		}
		w->name = (const char *)w->blob + w->at;
		uint32_t room = ((uint32_t)n + 4) & ~3U;
		if (room > w->end - w->at) {
			return false;
		}
		w->at += room;
	} else if (w->token == FDT_PROP) {
		if (w->end - w->at < 8) {
			return false;
		}
		w->vlen = be32(w->blob + w->at);
		uint32_t off = be32(w->blob + w->at + 4);
		w->at += 8;
		if (w->vlen > w->end - w->at || off >= w->strings_size ||
		    string_in(w->blob, w->strings + off, w->strings + w->strings_size) < 0) {
			return false;
		}
		uint32_t room = (w->vlen + 3) & ~3U;
		if (room > w->end - w->at) {
			return false;
		}
		w->name = (const char *)w->blob + w->strings + off;
		w->val = w->blob + w->at;
		w->at += room;
	}
	return w->token == FDT_BEGIN_NODE || w->token == FDT_END_NODE || w->token == FDT_PROP ||
	       w->token == FDT_END;
}

/* The size of the /memreserve/ entries with the last, which is zero; 0 if they are not all in the tree. */
static uint32_t
reserve_size(const uint8_t *blob)
{
	uint32_t from = be32(blob + 16), total = be32(blob + 4);
	for (uint32_t at = from; at <= total && total - at >= 16; at += 16) {
		if (!be32(blob + at) && !be32(blob + at + 4) && !be32(blob + at + 8) && !be32(blob + at + 12)) {
			return at + 16 - from;
		}
	}
	return 0;
}

/* Whether two blocks, by offset and size, share nothing. */
static bool
apart(uint32_t a, uint32_t asize, uint32_t b, uint32_t bsize)
{
	return a + asize <= b || b + bsize <= a;
}

/* Whether the tree's header and its three blocks, the reservations, the structure and the strings, are apart. */
static bool
blocks_good(const struct walk *w)
{
	uint32_t rsv = be32(w->blob + 16), size = reserve_size(w->blob), tree = w->end - w->at;
	return size && rsv >= FDT_HEADER && w->at >= FDT_HEADER && w->strings >= FDT_HEADER &&
	       apart(rsv, size, w->at, tree) && apart(rsv, size, w->strings, w->strings_size) &&
	       apart(w->at, tree, w->strings, w->strings_size);
}

size_t
fdt_total_size(const void *blob, size_t max)
{
	const uint8_t *p = blob;
	struct walk w;

	if (max < FDT_HEADER || be32(p) != FDT_MAGIC || be32(p + 4) > max || be32(p + 4) < FDT_HEADER ||
	    be32(p + 20) < 17 || be32(p + 24) > 17 || !walk_start(&w, p) || !blocks_good(&w)) {
		return 0;
	}
	int depth = 0, roots = 0;
	do {
		if (!walk_next(&w)) {
			return 0;
		}
		roots += depth == 0 && w.token == FDT_BEGIN_NODE;
		depth += w.token == FDT_BEGIN_NODE ? 1 : w.token == FDT_END_NODE ? -1 : 0;
		if (depth < 0 || depth > DEPTH_MAX || (depth == 0 && w.token == FDT_PROP)) {
			return 0;
		}
	} while (w.token != FDT_END);
	return depth == 0 && roots == 1 ? be32(p + 4) : 0;
}

size_t
fdt_edit_size(const void *blob, const struct fdt_boot *b)
{
	/* The new properties and node, with their names, take under 1 KB beside the boot-args, the seed and RAM. */
	return be32((const uint8_t *)blob + 4) + 1024 + b->seed_size + 128 * (size_t)b->nram + (b->bootargs ? len(b->bootargs) + 1 : 0);
}

static uint64_t
be64(const uint8_t *p)
{
	return (uint64_t)be32(p) << 32 | be32(p + 4);
}

bool
fdt_has_memory(const void *blob, struct fdt_range *lowest)
{
	struct walk w;
	int depth = 0;
	bool memory = false, found = false;

	if (!walk_start(&w, blob)) {
		return false;
	}
	while (walk_next(&w) && w.token != FDT_END) {
		if (w.token == FDT_BEGIN_NODE) {
			depth++;
			const char *m = "memory", *n = w.name;
			while (*m && *m == *n) {
				m++;
				n++;
			}
			memory = depth == 2 && !*m && (!*n || *n == '@');
		} else if (w.token == FDT_END_NODE) {
			depth--;
			memory = false;
		} else if (memory && same(w.name, "reg")) {
			/* Two cells of address and two of size on every board this loader is for. */
			for (uint32_t i = 0; i + 16 <= w.vlen; i += 16) {
				struct fdt_range r = { be64(w.val + i), be64(w.val + i + 8) };
				if (r.size && (!found || r.base < lowest->base)) {
					*lowest = r;
					found = true;
				}
			}
		}
	}
	return found;
}

const void *
fdt_root_prop(const void *blob, const char *name, uint32_t *length)
{
	struct walk w;
	int depth = 0;

	if (!walk_start(&w, blob)) {
		return NULL;
	}
	while (walk_next(&w) && w.token != FDT_END) {
		if (w.token == FDT_BEGIN_NODE) {
			if (++depth > 1) {
				return NULL;            /* a node's properties are before its nodes */
			}
		} else if (w.token == FDT_END_NODE) {
			return NULL;
		} else if (depth == 1 && same(w.name, name)) {
			*length = w.vlen;
			return w.val;
		}
	}
	return NULL;
}

/* A list of strings, as a property has them. Only whole ones count. */
struct list {
	const char *at;
	uint32_t left;
};

static struct list
root_list(const void *blob, const char *name)
{
	struct list l = { 0 };
	if (blob) {
		l.at = fdt_root_prop(blob, name, &l.left);
	}
	if (!l.at) {
		l.left = 0;
	}
	return l;
}

static const char *
next_string(struct list *l)
{
	for (uint32_t i = 0; i < l->left; i++) {
		if (!l->at[i]) {
			const char *s = l->at;
			l->at += i + 1;
			l->left -= i + 1;
			return s;
		}
	}
	return NULL;
}

/* Whether pattern stands for the strings a and b with a space between; b may be NULL. */
static bool
stands_for(const char *pattern, const char *a, const char *b)
{
	if (!*pattern || (*pattern == '*' && !pattern[1])) {
		return false;                   /* not for every machine */
	}
	for (;; pattern++) {
		char c = *a;
		if (c) {
			a++;
		} else if (b) {
			c = ' ';
			a = b;
			b = NULL;
		}
		if (*pattern == '*' && !pattern[1]) {
			return true;
		}
		if (*pattern != c) {
			return false;
		}
		if (!c) {
			return true;
		}
	}
}

unsigned
fdt_fits(const void *blob, const struct machine_names *names)
{
	struct list own = root_list(blob, "pie,machine-names");
	for (const char *n; (n = next_string(&own));) {
		if (names->vendor && names->product && stands_for(n, names->vendor, names->product)) {
			return 1000;
		}
		struct list theirs = root_list(names->tree, "compatible"), model = root_list(names->tree, "model");
		for (const char *c; (c = next_string(&theirs)) || (c = next_string(&model));) {
			if (stands_for(n, c, NULL)) {
				return 1000;
			}
		}
	}
	struct list first = root_list(blob, "compatible"), theirs = root_list(names->tree, "compatible");
	const char *mine = next_string(&first);
	unsigned rank = 999;
	for (const char *c; mine && rank && (c = next_string(&theirs)); rank--) {
		if (same(mine, c)) {
			return rank;
		}
	}
	return 0;
}

struct out {
	uint8_t *buf;
	size_t at, max;
	bool full;
	char *names;                    /* the new property names, for the strings block */
	size_t names_len, names_max;
	uint32_t names_base;
};

static void
put(struct out *o, const void *p, size_t n)
{
	if (o->full || n > o->max - o->at) {
		o->full = true;
		return;
	}
	for (size_t i = 0; i < n; i++) {
		o->buf[o->at + i] = ((const uint8_t *)p)[i];
	}
	o->at += n;
}

static void
put32(struct out *o, uint32_t v)
{
	uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
	put(o, b, 4);
}

static void
align(struct out *o, size_t to)
{
	static const uint8_t zero[8];
	put(o, zero, (to - o->at % to) % to);
}

static void
prop(struct out *o, const char *name, const void *val, size_t vlen)
{
	size_t n = len(name) + 1;
	put32(o, FDT_PROP);
	put32(o, (uint32_t)vlen);
	put32(o, o->names_base + (uint32_t)o->names_len);
	put(o, val, vlen);
	align(o, 4);
	if (n > o->names_max - o->names_len) {
		o->full = true;
		return;
	}
	for (size_t i = 0; i < n; i++) {
		o->names[o->names_len + i] = name[i];
	}
	o->names_len += n;
}

static void
prop_u64(struct out *o, const char *name, uint64_t a, uint64_t b, size_t n)
{
	uint8_t v[16];
	for (int i = 0; i < 8; i++) {
		v[i] = (uint8_t)(a >> (56 - 8 * i));
		v[8 + i] = (uint8_t)(b >> (56 - 8 * i));
	}
	prop(o, name, v, 8 * n);
}

static void
prop_u32(struct out *o, const char *name, uint32_t v)
{
	uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
	prop(o, name, b, 4);
}

static void
prop_str(struct out *o, const char *name, const char *s)
{
	prop(o, name, s, len(s) + 1);
}

/* The properties of /chosen that chosen_props sets. */
static bool
replaced(const char *name, const struct fdt_boot *b)
{
	return same(name, "linux,initrd-start") || same(name, "linux,initrd-end") ||
	       (b->bootargs && same(name, "bootargs")) || (b->seed && same(name, "rng-seed")) ||
	       (b->fb_base && (same(name, "#address-cells") || same(name, "#size-cells") || same(name, "ranges")));
}

static void
chosen_props(struct out *o, const struct fdt_boot *b)
{
	if (b->bootargs) {
		prop_str(o, "bootargs", b->bootargs);
	}
	prop_u64(o, "linux,initrd-start", b->initrd_start, 0, 1);
	prop_u64(o, "linux,initrd-end", b->initrd_end, 0, 1);
	if (b->seed) {
		prop(o, "rng-seed", b->seed, b->seed_size);
	}
	if (b->fb_base) {
		prop_u32(o, "#address-cells", 2);
		prop_u32(o, "#size-cells", 2);
		prop(o, "ranges", "", 0);
	}
}

static void
chosen_nodes(struct out *o, const struct fdt_boot *b)
{
	if (!b->fb_base) {
		return;
	}
	put32(o, FDT_BEGIN_NODE);
	put(o, "framebuffer", 12);
	prop_str(o, "compatible", "simple-framebuffer");
	prop_u64(o, "reg", b->fb_base, (uint64_t)b->fb_stride * b->fb_height, 2);
	prop_u32(o, "width", b->fb_width);
	prop_u32(o, "height", b->fb_height);
	prop_u32(o, "stride", b->fb_stride);
	prop_str(o, "format", "x8r8g8b8");
	put32(o, FDT_END_NODE);
}

static void
memory_nodes(struct out *o, const struct fdt_boot *b)
{
	for (unsigned i = 0; i < b->nram; i++) {
		char name[24] = "memory@";
		unsigned n = 7, shift = 60;
		while (shift && !(b->ram[i].base >> shift & 15)) {
			shift -= 4;
		}
		for (;; shift -= 4) {
			name[n++] = "0123456789abcdef"[b->ram[i].base >> shift & 15];
			if (!shift) {
				break;
			}
		}
		put32(o, FDT_BEGIN_NODE);
		put(o, name, n + 1);
		align(o, 4);
		prop_str(o, "device_type", "memory");
		prop_u64(o, "reg", b->ram[i].base, b->ram[i].size, 2);
		put32(o, FDT_END_NODE);
	}
}

/* Whether the root's nodes have two cells of address and two of size, as memory_nodes() writes them. */
static bool
two_cells(const void *blob)
{
	uint32_t alen, slen;
	const uint8_t *a = fdt_root_prop(blob, "#address-cells", &alen), *s = fdt_root_prop(blob, "#size-cells", &slen);
	return a && s && alen == 4 && slen == 4 && be32(a) == 2 && be32(s) == 2;
}

size_t
fdt_edit(const void *blob, const struct fdt_boot *b, void *out, size_t outlen)
{
	const uint8_t *in = blob;
	char names[512];
	struct walk w;
	struct out o = { .buf = out, .max = outlen, .names = names, .names_max = sizeof(names) };

	if (!walk_start(&w, in) || (b->nram && !two_cells(blob))) {
		return 0;
	}
	o.names_base = w.strings_size;
	static const uint8_t zero[FDT_HEADER];
	put(&o, zero, FDT_HEADER);
	/* The /memreserve/ entries, up to the one that is zero. */
	uint32_t reserved = reserve_size(in);
	if (!reserved) {
		return 0;
	}
	put(&o, in + be32(in + 16), reserved);
	size_t structure = o.at;
	int depth = 0;
	bool chosen = false, done = false;
	do {
		if (!walk_next(&w)) {
			return 0;
		}
		if (w.token == FDT_END_NODE) {
			if (depth == 2 && chosen) {
				chosen_nodes(&o, b);
				chosen = false;
			} else if (depth == 1 && !done) {
				put32(&o, FDT_BEGIN_NODE);
				put(&o, "chosen\0", 8);
				chosen_props(&o, b);
				chosen_nodes(&o, b);
				put32(&o, FDT_END_NODE);
				done = true;
			}
			if (depth == 1) {
				memory_nodes(&o, b);
			}
			depth--;
		} else if (w.token == FDT_BEGIN_NODE) {
			depth++;
		} else if (w.token == FDT_PROP && depth == 2 && chosen && replaced(w.name, b)) {
			continue;
		}
		put(&o, in + w.start, w.at - w.start);
		if (w.token == FDT_BEGIN_NODE && depth == 2 && !done && same(w.name, "chosen")) {
			chosen = done = true;
			chosen_props(&o, b);
		}
	} while (w.token != FDT_END);
	size_t strings = o.at;
	put(&o, in + w.strings, w.strings_size);
	put(&o, names, o.names_len);
	align(&o, 8);
	if (o.full) {
		return 0;
	}
	size_t size = o.at;
	o.at = 0;
	put32(&o, FDT_MAGIC);
	put32(&o, (uint32_t)size);
	put32(&o, (uint32_t)structure);
	put32(&o, (uint32_t)strings);
	put32(&o, FDT_HEADER);
	put32(&o, 17);
	put32(&o, 16);
	put(&o, in + 28, 4);            /* boot_cpuid_phys */
	put32(&o, (uint32_t)(w.strings_size + o.names_len));
	put32(&o, (uint32_t)(strings - structure));
	return size;
}
