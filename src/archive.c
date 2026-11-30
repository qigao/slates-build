#include "build.h"

#include <core/error_codes.h>
#include <core/zstd.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* ---- Byte buffer (owned with malloc/realloc/free for large payloads) ---- */

typedef struct {
  uint8_t *data;
  size_t len;
  size_t cap;
} ByteBuf;

static void buf_free(ByteBuf *b) {
  free(b->data);
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
}

static void buf_reserve(ByteBuf *b, size_t extra) {
  if (extra > SIZE_MAX - b->len)
    fail("archive: buffer size overflow");
  const size_t need = b->len + extra;
  if (need <= b->cap)
    return;
  size_t next = b->cap ? b->cap : 4096;
  while (next < need) {
    if (next > SIZE_MAX / 2) {
      next = need;
      break;
    }
    next *= 2;
  }
  uint8_t *p = realloc(b->data, next);
  if (!p)
    fail("archive: out of memory");
  b->data = p;
  b->cap = next;
}

static void buf_push(ByteBuf *b, const void *src, size_t n) {
  if (!n)
    return;
  buf_reserve(b, n);
  memcpy(b->data + b->len, src, n);
  b->len += n;
}

static void buf_push_u8(ByteBuf *b, uint8_t v) {
  buf_reserve(b, 1);
  b->data[b->len++] = v;
}

static void buf_push_le16(ByteBuf *b, uint16_t v) {
  uint8_t tmp[2] = {(uint8_t)(v & 0xFFu), (uint8_t)((v >> 8) & 0xFFu)};
  buf_push(b, tmp, 2);
}

static void buf_push_le32(ByteBuf *b, uint32_t v) {
  uint8_t tmp[4] = {(uint8_t)(v & 0xFFu), (uint8_t)((v >> 8) & 0xFFu),
                    (uint8_t)((v >> 16) & 0xFFu), (uint8_t)((v >> 24) & 0xFFu)};
  buf_push(b, tmp, 4);
}

static void buf_push_zeros(ByteBuf *b, size_t n) {
  if (!n)
    return;
  buf_reserve(b, n);
  memset(b->data + b->len, 0, n);
  b->len += n;
}

static uint16_t rd_le16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p) {
  return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

/* ---- CRC-32 (IEEE 802.3) ---- */

static uint32_t crc32_calc(const uint8_t *data, size_t len) {
  static uint32_t table[256];
  static bool ready = false;
  if (!ready) {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k)
        c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      table[i] = c;
    }
    ready = true;
  }
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i)
    c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
  return c ^ 0xFFFFFFFFu;
}

/* ---- Zstd (via Salts::Core core/zstd.h) ---- */

static void zstd_compress_buf(const uint8_t *src, size_t src_len, int level,
                              ByteBuf *out) {
  if (level != 0 &&
      (level < zstd_min_level() || level > zstd_max_level()))
    failf("fs zstd: level {} out of range [{}..{}]", level, zstd_min_level(),
          zstd_max_level());
  size_t bound = 0;
  int rc = zstd_compress_bound(src_len, &bound);
  if (rc != SALTS_OK)
    failf("fs zstd: compress_bound failed ({})", rc);
  buf_reserve(out, bound);
  size_t written = 0;
  rc = zstd_compress(out->data + out->len, bound, &written, src, src_len,
                     level);
  if (rc != SALTS_OK)
    failf("fs zstd: compress failed ({})", rc);
  out->len += written;
}

static void zstd_decompress_buf(const uint8_t *src, size_t src_len,
                                ByteBuf *out) {
  size_t expected = 0;
  int rc = zstd_frame_content_size(src, src_len, &expected);
  if (rc == SALTS_OK) {
    if (expected == 0)
      return;
    buf_reserve(out, expected);
    size_t written = 0;
    rc = zstd_decompress(out->data + out->len, expected, &written, src,
                         src_len);
    if (rc != SALTS_OK)
      failf("fs unzstd: decompress failed ({})", rc);
    out->len += written;
    return;
  }
  if (rc != SALTS_ENOTSUP)
    failf("fs unzstd: invalid zstd frame ({})", rc);
  /* Streaming frame without declared content size: grow buffer until it fits. */
  size_t cap = src_len < 16384 ? 65536 : src_len * 4;
  const size_t limit = (size_t)512 * 1024 * 1024;
  for (;;) {
    uint8_t *tmp = malloc(cap);
    if (!tmp)
      fail("fs unzstd: out of memory");
    size_t written = 0;
    rc = zstd_decompress(tmp, cap, &written, src, src_len);
    if (rc == SALTS_OK) {
      buf_push(out, tmp, written);
      free(tmp);
      return;
    }
    free(tmp);
    if (rc != SALTS_ENOSPC || cap >= limit)
      failf("fs unzstd: decompress failed ({})", rc);
    cap = cap > limit / 2 ? limit : cap * 2;
  }
}

/* ---- RFC 1951 DEFLATE Inflate ---- */

typedef struct {
  const uint8_t *src;
  size_t len;
  size_t pos;
  uint32_t bits;
  int nbits;
} BitReader;

static uint32_t br_read(BitReader *br, int count) {
  while (br->nbits < count) {
    if (br->pos >= br->len)
      fail("archive: truncated deflate stream");
    br->bits |= (uint32_t)br->src[br->pos++] << br->nbits;
    br->nbits += 8;
  }
  const uint32_t v = br->bits & ((1u << count) - 1u);
  br->bits >>= count;
  br->nbits -= count;
  return v;
}

static void br_align_byte(BitReader *br) {
  const int drop = br->nbits & 7;
  br->bits >>= drop;
  br->nbits -= drop;
}

static uint8_t br_read_byte_aligned(BitReader *br) {
  if (br->nbits >= 8) {
    const uint8_t v = (uint8_t)(br->bits & 0xFFu);
    br->bits >>= 8;
    br->nbits -= 8;
    return v;
  }
  if (br->pos >= br->len)
    fail("archive: truncated deflate stream");
  return br->src[br->pos++];
}

#define HUFF_MAX_BITS 15
#define HUFF_MAX_SYMS 320

typedef struct {
  uint16_t count[HUFF_MAX_BITS + 1];
  uint16_t symbol[HUFF_MAX_SYMS];
} HuffTable;

static void huff_build(HuffTable *t, const uint8_t *lengths, int nsyms) {
  memset(t->count, 0, sizeof(t->count));
  for (int i = 0; i < nsyms; ++i) {
    if (lengths[i] > HUFF_MAX_BITS)
      fail("archive: invalid Huffman code length");
    t->count[lengths[i]]++;
  }
  if (t->count[0] == (uint16_t)nsyms)
    return;
  int left = 1;
  for (int len = 1; len <= HUFF_MAX_BITS; ++len) {
    left <<= 1;
    left -= t->count[len];
    if (left < 0)
      fail("archive: oversubscribed Huffman tree");
  }
  uint16_t offs[HUFF_MAX_BITS + 1];
  offs[1] = 0;
  for (int len = 1; len < HUFF_MAX_BITS; ++len)
    offs[len + 1] = (uint16_t)(offs[len] + t->count[len]);
  for (int sym = 0; sym < nsyms; ++sym) {
    if (lengths[sym] != 0)
      t->symbol[offs[lengths[sym]]++] = (uint16_t)sym;
  }
}

static int huff_decode(BitReader *br, const HuffTable *t) {
  int code = 0;
  int first = 0;
  int index = 0;
  for (int len = 1; len <= HUFF_MAX_BITS; ++len) {
    code |= (int)br_read(br, 1);
    const int count = t->count[len];
    if (code - count < first)
      return t->symbol[index + (code - first)];
    index += count;
    first = (first + count) << 1;
    code <<= 1;
  }
  fail("archive: invalid Huffman symbol");
}

static void inflate_codes(BitReader *br, const HuffTable *litlen,
                          const HuffTable *dist, ByteBuf *out) {
  static const uint16_t len_base[29] = {
      3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
      31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
  static const uint8_t len_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
                                        1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
                                        4, 4, 4, 4, 5, 5, 5, 5, 0};
  static const uint16_t dist_base[30] = {
      1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
      33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
      1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
  static const uint8_t dist_extra[30] = {0, 0, 0,  0,  1,  1,  2,  2,  3,  3,
                                         4, 4, 5,  5,  6,  6,  7,  7,  8,  8,
                                         9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
  for (;;) {
    const int sym = huff_decode(br, litlen);
    if (sym < 256) {
      buf_push_u8(out, (uint8_t)sym);
    } else if (sym == 256) {
      return;
    } else {
      const int li = sym - 257;
      if (li < 0 || li >= 29)
        fail("archive: invalid deflate length code");
      const size_t length =
          (size_t)len_base[li] + (size_t)br_read(br, len_extra[li]);
      const int di = huff_decode(br, dist);
      if (di < 0 || di >= 30)
        fail("archive: invalid deflate distance code");
      const size_t distance =
          (size_t)dist_base[di] + (size_t)br_read(br, dist_extra[di]);
      if (distance > out->len)
        fail("archive: deflate distance exceeds output");
      buf_reserve(out, length);
      for (size_t k = 0; k < length; ++k) {
        out->data[out->len] = out->data[out->len - distance];
        out->len++;
      }
    }
  }
}

static size_t inflate_raw(const uint8_t *src, size_t src_len, ByteBuf *out) {
  BitReader br = {src, src_len, 0, 0, 0};
  int bfinal = 0;
  do {
    bfinal = (int)br_read(&br, 1);
    const int btype = (int)br_read(&br, 2);
    if (btype == 0) {
      br_align_byte(&br);
      const uint16_t len = (uint16_t)((uint16_t)br_read_byte_aligned(&br) |
                                      ((uint16_t)br_read_byte_aligned(&br) << 8));
      const uint16_t nlen = (uint16_t)((uint16_t)br_read_byte_aligned(&br) |
                                       ((uint16_t)br_read_byte_aligned(&br) << 8));
      if ((uint16_t)(len ^ 0xFFFFu) != nlen)
        fail("archive: corrupt stored deflate block");
      buf_reserve(out, len);
      for (uint16_t i = 0; i < len; ++i)
        out->data[out->len++] = br_read_byte_aligned(&br);
    } else if (btype == 1) {
      uint8_t lit_lengths[288];
      uint8_t dist_lengths[32];
      for (int i = 0; i <= 143; ++i)
        lit_lengths[i] = 8;
      for (int i = 144; i <= 255; ++i)
        lit_lengths[i] = 9;
      for (int i = 256; i <= 279; ++i)
        lit_lengths[i] = 7;
      for (int i = 280; i <= 287; ++i)
        lit_lengths[i] = 8;
      for (int i = 0; i < 32; ++i)
        dist_lengths[i] = 5;
      HuffTable lt, dt;
      huff_build(&lt, lit_lengths, 288);
      huff_build(&dt, dist_lengths, 32);
      inflate_codes(&br, &lt, &dt, out);
    } else if (btype == 2) {
      static const uint8_t cl_order[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                           11, 4,  12, 3, 13, 2, 14, 1, 15};
      const int hlit = (int)br_read(&br, 5) + 257;
      const int hdist = (int)br_read(&br, 5) + 1;
      const int hclen = (int)br_read(&br, 4) + 4;
      if (hlit > 286 || hdist > 30)
        fail("archive: invalid dynamic Huffman header");
      uint8_t cl_lengths[19];
      memset(cl_lengths, 0, sizeof(cl_lengths));
      for (int i = 0; i < hclen; ++i)
        cl_lengths[cl_order[i]] = (uint8_t)br_read(&br, 3);
      HuffTable clt;
      huff_build(&clt, cl_lengths, 19);
      uint8_t lengths[320];
      memset(lengths, 0, sizeof(lengths));
      int idx = 0;
      const int total = hlit + hdist;
      while (idx < total) {
        const int sym = huff_decode(&br, &clt);
        if (sym < 16) {
          lengths[idx++] = (uint8_t)sym;
        } else if (sym == 16) {
          if (idx == 0)
            fail("archive: invalid Huffman repeat");
          const int rep = (int)br_read(&br, 2) + 3;
          if (idx + rep > total)
            fail("archive: Huffman repeat overflow");
          const uint8_t prev = lengths[idx - 1];
          for (int k = 0; k < rep; ++k)
            lengths[idx++] = prev;
        } else if (sym == 17) {
          const int rep = (int)br_read(&br, 3) + 3;
          if (idx + rep > total)
            fail("archive: Huffman zero-repeat overflow");
          for (int k = 0; k < rep; ++k)
            lengths[idx++] = 0;
        } else if (sym == 18) {
          const int rep = (int)br_read(&br, 7) + 11;
          if (idx + rep > total)
            fail("archive: Huffman long-zero-repeat overflow");
          for (int k = 0; k < rep; ++k)
            lengths[idx++] = 0;
        } else {
          fail("archive: invalid code-length symbol");
        }
      }
      if (lengths[256] == 0)
        fail("archive: missing end-of-block Huffman code");
      HuffTable lt, dt;
      huff_build(&lt, lengths, hlit);
      huff_build(&dt, lengths + hlit, hdist);
      inflate_codes(&br, &lt, &dt, out);
    } else {
      fail("archive: invalid deflate block type");
    }
  } while (!bfinal);
  br_align_byte(&br);
  return br.pos - (size_t)(br.nbits / 8);
}

/* ---- RFC 1951 DEFLATE Compress (LZ77 hash-chain + fixed Huffman) ---- */

typedef struct {
  ByteBuf *out;
  uint32_t bits;
  int nbits;
} BitWriter;

static void bw_write(BitWriter *bw, uint32_t val, int count) {
  bw->bits |= val << bw->nbits;
  bw->nbits += count;
  while (bw->nbits >= 8) {
    buf_push_u8(bw->out, (uint8_t)(bw->bits & 0xFFu));
    bw->bits >>= 8;
    bw->nbits -= 8;
  }
}

static void bw_flush(BitWriter *bw) {
  if (bw->nbits > 0) {
    buf_push_u8(bw->out, (uint8_t)(bw->bits & 0xFFu));
    bw->bits = 0;
    bw->nbits = 0;
  }
}

static uint32_t bit_reverse(uint32_t v, int bits) {
  uint32_t r = 0;
  for (int i = 0; i < bits; ++i) {
    r = (r << 1) | (v & 1u);
    v >>= 1;
  }
  return r;
}

static void bw_fixed_lit(BitWriter *bw, int sym) {
  uint32_t code = 0;
  int bits = 0;
  if (sym <= 143) {
    code = (uint32_t)(0x30 + sym);
    bits = 8;
  } else if (sym <= 255) {
    code = (uint32_t)(0x190 + (sym - 144));
    bits = 9;
  } else if (sym <= 279) {
    code = (uint32_t)(sym - 256);
    bits = 7;
  } else {
    code = (uint32_t)(0xC0 + (sym - 280));
    bits = 8;
  }
  bw_write(bw, bit_reverse(code, bits), bits);
}

static void bw_fixed_match(BitWriter *bw, size_t length, size_t distance) {
  static const uint16_t len_base[29] = {
      3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
      31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
  static const uint8_t len_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
                                        1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
                                        4, 4, 4, 4, 5, 5, 5, 5, 0};
  static const uint16_t dist_base[30] = {
      1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
      33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
      1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
  static const uint8_t dist_extra[30] = {0, 0, 0,  0,  1,  1,  2,  2,  3,  3,
                                         4, 4, 5,  5,  6,  6,  7,  7,  8,  8,
                                         9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
  int li = 28;
  for (int i = 0; i < 28; ++i) {
    if (length < len_base[i + 1]) {
      li = i;
      break;
    }
  }
  bw_fixed_lit(bw, 257 + li);
  if (len_extra[li] > 0)
    bw_write(bw, (uint32_t)(length - len_base[li]), len_extra[li]);

  int di = 29;
  for (int i = 0; i < 29; ++i) {
    if (distance < dist_base[i + 1]) {
      di = i;
      break;
    }
  }
  bw_write(bw, bit_reverse((uint32_t)di, 5), 5);
  if (dist_extra[di] > 0)
    bw_write(bw, (uint32_t)(distance - dist_base[di]), dist_extra[di]);
}

#define DEFLATE_HASH_BITS 12
#define DEFLATE_HASH_SIZE (1u << DEFLATE_HASH_BITS)
#define DEFLATE_WIN_SIZE 32768u
#define DEFLATE_WIN_MASK (DEFLATE_WIN_SIZE - 1u)

static uint32_t lz_hash3(const uint8_t *p) {
  const uint32_t v = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
  return ((v * 0x1E35A7BDu) >> (32 - DEFLATE_HASH_BITS)) &
         (DEFLATE_HASH_SIZE - 1u);
}

static void deflate_raw(const uint8_t *src, size_t src_len, ByteBuf *out) {
  BitWriter bw = {out, 0, 0};
  bw_write(&bw, 1u, 1); /* BFINAL = 1 */
  bw_write(&bw, 1u, 2); /* BTYPE = 1 (fixed Huffman) */
  if (src_len == 0) {
    bw_fixed_lit(&bw, 256);
    bw_flush(&bw);
    return;
  }

  int32_t *head = malloc(DEFLATE_HASH_SIZE * sizeof(int32_t));
  int32_t *prev = malloc(DEFLATE_WIN_SIZE * sizeof(int32_t));
  if (!head || !prev) {
    free(head);
    free(prev);
    fail("archive: out of memory");
  }
  for (size_t i = 0; i < DEFLATE_HASH_SIZE; ++i)
    head[i] = -1;
  for (size_t i = 0; i < DEFLATE_WIN_SIZE; ++i)
    prev[i] = -1;

  size_t pos = 0;
  while (pos < src_len) {
    size_t best_len = 0;
    size_t best_dist = 0;
    if (pos + 3 <= src_len) {
      const uint32_t h = lz_hash3(src + pos);
      int32_t cand = head[h];
      prev[pos & DEFLATE_WIN_MASK] = cand;
      head[h] = (int32_t)pos;
      const size_t max_len = src_len - pos < 258 ? src_len - pos : 258;
      int steps = 0;
      while (cand >= 0 && steps < 32) {
        const size_t dist = pos - (size_t)cand;
        if (dist == 0 || dist > DEFLATE_WIN_SIZE)
          break;
        if (src[(size_t)cand] == src[pos] &&
            src[(size_t)cand + best_len] == src[pos + best_len]) {
          size_t m = 0;
          while (m < max_len && src[(size_t)cand + m] == src[pos + m])
            ++m;
          if (m >= 3 && m > best_len) {
            best_len = m;
            best_dist = dist;
            if (m == max_len)
              break;
          }
        }
        const int32_t next = prev[(size_t)cand & DEFLATE_WIN_MASK];
        if (next >= cand)
          break;
        cand = next;
        ++steps;
      }
    }
    if (best_len >= 3) {
      bw_fixed_match(&bw, best_len, best_dist);
      const size_t end = pos + best_len;
      for (size_t k = pos + 1; k < end && k + 3 <= src_len; ++k) {
        const uint32_t h = lz_hash3(src + k);
        prev[k & DEFLATE_WIN_MASK] = head[h];
        head[h] = (int32_t)k;
      }
      pos = end;
    } else {
      bw_fixed_lit(&bw, src[pos]);
      ++pos;
    }
  }
  bw_fixed_lit(&bw, 256);
  bw_flush(&bw);
  free(head);
  free(prev);
}

/* ---- Gzip (RFC 1952) ---- */

static void gzip_compress_buf(const uint8_t *src, size_t src_len, ByteBuf *out) {
  static const uint8_t header[10] = {0x1Fu, 0x8Bu, 0x08u, 0x00u, 0x00u,
                                     0x00u, 0x00u, 0x00u, 0x00u, 0x03u};
  buf_push(out, header, sizeof(header));
  deflate_raw(src, src_len, out);
  buf_push_le32(out, crc32_calc(src, src_len));
  buf_push_le32(out, (uint32_t)(src_len & 0xFFFFFFFFu));
}

static void gzip_decompress_buf(const uint8_t *src, size_t src_len,
                                ByteBuf *out) {
  size_t pos = 0;
  if (src_len < 18)
    fail("archive: truncated gzip stream");
  while (pos < src_len) {
    if (src_len - pos < 18 || src[pos] != 0x1Fu || src[pos + 1] != 0x8Bu ||
        src[pos + 2] != 0x08u)
      fail("archive: invalid gzip header");
    const uint8_t flg = src[pos + 3];
    pos += 10;
    if (flg & 0x04u) {
      if (src_len - pos < 2)
        fail("archive: truncated gzip FEXTRA");
      const uint16_t xlen = rd_le16(src + pos);
      pos += 2;
      if (src_len - pos < xlen)
        fail("archive: truncated gzip FEXTRA payload");
      pos += xlen;
    }
    if (flg & 0x08u) {
      while (pos < src_len && src[pos] != 0)
        ++pos;
      if (pos >= src_len)
        fail("archive: truncated gzip FNAME");
      ++pos;
    }
    if (flg & 0x10u) {
      while (pos < src_len && src[pos] != 0)
        ++pos;
      if (pos >= src_len)
        fail("archive: truncated gzip FCOMMENT");
      ++pos;
    }
    if (flg & 0x02u) {
      if (src_len - pos < 2)
        fail("archive: truncated gzip FHCRC");
      pos += 2;
    }
    const size_t start_out = out->len;
    const size_t consumed = inflate_raw(src + pos, src_len - pos, out);
    pos += consumed;
    if (src_len - pos < 8)
      fail("archive: truncated gzip trailer");
    const uint32_t expected_crc = rd_le32(src + pos);
    const uint32_t expected_size = rd_le32(src + pos + 4);
    pos += 8;
    const size_t member_len = out->len - start_out;
    const uint32_t actual_crc = crc32_calc(out->data + start_out, member_len);
    if (actual_crc != expected_crc ||
        (uint32_t)(member_len & 0xFFFFFFFFu) != expected_size)
      fail("archive: gzip checksum or size mismatch");
  }
}

/* ---- Archive path safety & entry collection ---- */

static const char *sanitize_archive_path(const char *raw, int strip,
                                         bool *skipped) {
  *skipped = false;
  if (!raw || !*raw) {
    *skipped = true;
    return NULL;
  }
  Text norm = {0};
  const char *p = raw;
  if (p[0] == '/' || p[0] == '\\')
    failf("archive: refusing absolute path '{}'", raw);
  if (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) &&
      p[1] == ':')
    failf("archive: refusing drive-qualified path '{}'", raw);

  int kept = 0;
  int seen = 0;
  while (*p) {
    while (*p == '/' || *p == '\\')
      ++p;
    if (!*p)
      break;
    const char *seg = p;
    while (*p && *p != '/' && *p != '\\')
      ++p;
    const size_t n = (size_t)(p - seg);
    if (n == 1 && seg[0] == '.')
      continue;
    if (n == 2 && seg[0] == '.' && seg[1] == '.')
      failf("archive: refusing path traversal '{}'", raw);
    if (seen < strip) {
      ++seen;
      continue;
    }
    ++seen;
    if (kept > 0)
      append(&norm, "/");
    append_n(&norm, seg, n);
    ++kept;
  }
  if (kept == 0) {
    *skipped = true;
    return NULL;
  }
  return contents(&norm);
}

static void validate_symlink_target(const char *dest_root, const char *link_abs,
                                    const char *target) {
  if (!target || !*target)
    fail("archive: empty symlink target");
  if (target[0] == '/' || target[0] == '\\' ||
      (((target[0] >= 'A' && target[0] <= 'Z') ||
        (target[0] >= 'a' && target[0] <= 'z')) &&
       target[1] == ':'))
    failf("archive: refusing absolute symlink target '{}'", target);
  const char *resolved = path(parent(link_abs), target);
  if (!inside(dest_root, resolved))
    failf("archive: refusing symlink target escaping destination: '{}'",
          target);
}

typedef enum {
  ENTRY_FILE,
  ENTRY_DIR,
  ENTRY_SYMLINK
} EntryKind;

typedef struct {
  const char *arc_path;
  const char *disk_path;
  const char *link_target;
  EntryKind kind;
  int mode;
} PackEntry;

typedef struct {
  PackEntry *items;
  size_t count;
  size_t cap;
} PackList;

static void pack_add(PackList *list, PackEntry e) {
  list->items =
      reserve(list->items, list->count + 1, &list->cap, sizeof(*list->items));
  list->items[list->count++] = e;
}

static void collect_pack_entries(PackList *list, const char *disk_path,
                                 const char *arc_path) {
  if (is_link(disk_path)) {
    const char *target = read_symlink(disk_path);
    pack_add(list, (PackEntry){arc_path, disk_path, target, ENTRY_SYMLINK,
                               0777});
    return;
  }
  if (is_dir(disk_path)) {
    pack_add(list, (PackEntry){arc_path, disk_path, NULL, ENTRY_DIR,
                               file_mode(disk_path) | 0755});
    Strings names = {0};
    list_dir_all(disk_path, &names);
    sort_strings(&names);
    for (size_t i = 0; i < names.count; ++i) {
      const char *child_disk = path(disk_path, names.items[i]);
      const char *child_arc =
          format_string("{}/{}", arc_path, names.items[i]);
      collect_pack_entries(list, child_disk, child_arc);
    }
    return;
  }
  if (is_file(disk_path)) {
    pack_add(list, (PackEntry){arc_path, disk_path, NULL, ENTRY_FILE,
                               file_mode(disk_path)});
    return;
  }
  failf("fs pack: input path does not exist: '{}'", disk_path);
}

/* ---- TAR (POSIX ustar + PAX x) ---- */

static void tar_write_octal(uint8_t *dst, size_t width, uint64_t val) {
  /* width bytes including trailing NUL */
  memset(dst, '0', width - 1);
  dst[width - 1] = '\0';
  size_t i = width - 1;
  while (i > 0) {
    --i;
    dst[i] = (uint8_t)('0' + (val & 7u));
    val >>= 3;
    if (val == 0)
      break;
  }
}

static void tar_emit_header(ByteBuf *tar, const char *name, int mode,
                            uint64_t size, char typeflag,
                            const char *linkname) {
  uint8_t hdr[512];
  memset(hdr, 0, sizeof(hdr));
  const size_t nlen = strlen(name);
  memcpy(hdr, name, nlen < 100 ? nlen : 100);
  tar_write_octal(hdr + 100, 8, (uint64_t)(mode & 07777));
  tar_write_octal(hdr + 108, 8, 0);
  tar_write_octal(hdr + 116, 8, 0);
  tar_write_octal(hdr + 124, 12, size <= 077777777777ULL ? size : 0);
  tar_write_octal(hdr + 136, 12, 0);
  memset(hdr + 148, ' ', 8);
  hdr[156] = (uint8_t)typeflag;
  if (linkname) {
    const size_t llen = strlen(linkname);
    memcpy(hdr + 157, linkname, llen < 100 ? llen : 100);
  }
  memcpy(hdr + 257, "ustar", 6);
  hdr[263] = '0';
  hdr[264] = '0';

  uint32_t sum = 0;
  for (size_t i = 0; i < 512; ++i)
    sum += hdr[i];
  tar_write_octal(hdr + 148, 7, sum);
  hdr[155] = ' ';
  buf_push(tar, hdr, 512);
}

static void pax_append_record(Text *pax, const char *key, const char *val) {
  /* Format: "<len> <key>=<val>\n" where <len> includes itself. */
  const size_t body = strlen(key) + 1 + strlen(val) + 1;
  size_t digits = 1;
  for (;;) {
    const size_t total = digits + 1 + body;
    size_t actual_digits = 0;
    for (size_t x = total; x > 0; x /= 10)
      ++actual_digits;
    if (actual_digits == digits) {
      append_format(pax, "{} {}={}\n", (unsigned long long)total, key, val);
      return;
    }
    digits = actual_digits;
  }
}

static bool has_non_ascii(const char *s) {
  for (; *s; ++s) {
    if ((unsigned char)*s >= 0x80u)
      return true;
  }
  return false;
}

static void pack_tar_buf(const PackList *list, ByteBuf *tar) {
  for (size_t i = 0; i < list->count; ++i) {
    const PackEntry *e = &list->items[i];
    const char *name =
        e->kind == ENTRY_DIR ? format_string("{}/", e->arc_path) : e->arc_path;
    size_t file_len = 0;
    const char *file_data = NULL;
    if (e->kind == ENTRY_FILE)
      file_data = read_file(e->disk_path, &file_len);

    const bool need_pax =
        strlen(name) > 99 || has_non_ascii(name) ||
        (e->link_target &&
         (strlen(e->link_target) > 99 || has_non_ascii(e->link_target))) ||
        (uint64_t)file_len > 077777777777ULL;
    if (need_pax) {
      Text pax = {0};
      pax_append_record(&pax, "path", name);
      if (e->link_target)
        pax_append_record(&pax, "linkpath", e->link_target);
      if ((uint64_t)file_len > 077777777777ULL)
        pax_append_record(&pax, "size",
                          format_string("{}", (unsigned long long)file_len));
      tar_emit_header(tar, "PaxHeader", 0644, pax.length, 'x', NULL);
      buf_push(tar, contents(&pax), pax.length);
      const size_t pad = (512 - (pax.length & 511u)) & 511u;
      buf_push_zeros(tar, pad);
    }

    const char typeflag = e->kind == ENTRY_DIR       ? '5'
                          : e->kind == ENTRY_SYMLINK ? '2'
                                                     : '0';
    tar_emit_header(tar, name, e->mode, (uint64_t)file_len, typeflag,
                    e->link_target);
    if (file_len > 0) {
      buf_push(tar, file_data, file_len);
      const size_t pad = (512 - (file_len & 511u)) & 511u;
      buf_push_zeros(tar, pad);
    }
  }
  buf_push_zeros(tar, 1024);
}

static bool tar_block_is_zero(const uint8_t *blk) {
  for (size_t i = 0; i < 512; ++i) {
    if (blk[i] != 0)
      return false;
  }
  return true;
}

static uint64_t tar_parse_octal(const uint8_t *p, size_t n) {
  /* Support GNU base-256 extension (leading 0x80) as well as standard octal. */
  if (n > 0 && (p[0] & 0x80u)) {
    uint64_t v = (uint64_t)(p[0] & 0x7Fu);
    for (size_t i = 1; i < n; ++i)
      v = (v << 8) | p[i];
    return v;
  }
  size_t i = 0;
  while (i < n && (p[i] == ' ' || p[i] == '\0'))
    ++i;
  uint64_t v = 0;
  for (; i < n && p[i] >= '0' && p[i] <= '7'; ++i)
    v = (v << 3) | (uint64_t)(p[i] - '0');
  return v;
}

static bool tar_verify_checksum(const uint8_t *hdr) {
  const uint64_t expected = tar_parse_octal(hdr + 148, 8);
  uint64_t usum = 0;
  int64_t ssum = 0;
  for (size_t i = 0; i < 512; ++i) {
    const uint8_t b = (i >= 148 && i < 156) ? (uint8_t)' ' : hdr[i];
    usum += b;
    ssum += (int8_t)b;
  }
  return expected == usum || (ssum >= 0 && expected == (uint64_t)ssum);
}

static const char *tar_cstr(const uint8_t *p, size_t max_len) {
  size_t n = 0;
  while (n < max_len && p[n] != 0)
    ++n;
  return slice((const char *)p, n);
}

static void parse_pax_records(const uint8_t *data, size_t len,
                              const char **pax_path, const char **pax_link,
                              uint64_t *pax_size, bool *has_pax_size) {
  size_t pos = 0;
  while (pos < len) {
    size_t sp = pos;
    while (sp < len && data[sp] >= '0' && data[sp] <= '9')
      ++sp;
    if (sp == pos || sp >= len || data[sp] != ' ')
      break;
    size_t rec_len = 0;
    for (size_t i = pos; i < sp; ++i)
      rec_len = rec_len * 10 + (size_t)(data[i] - '0');
    if (rec_len == 0 || pos + rec_len > len)
      break;
    const size_t kv_start = sp + 1;
    const size_t kv_end =
        pos + rec_len - (data[pos + rec_len - 1] == '\n' ? 1 : 0);
    size_t eq = kv_start;
    while (eq < kv_end && data[eq] != '=')
      ++eq;
    if (eq < kv_end) {
      const char *k = slice((const char *)data + kv_start, eq - kv_start);
      const char *v = slice((const char *)data + eq + 1, kv_end - eq - 1);
      if (same(k, "path"))
        *pax_path = v;
      else if (same(k, "linkpath"))
        *pax_link = v;
      else if (same(k, "size")) {
        char *end = NULL;
        *pax_size = strtoull(v, &end, 10);
        *has_pax_size = (end && *end == '\0');
      }
    }
    pos += rec_len;
  }
}

static void unpack_tar_buf(const uint8_t *data, size_t len,
                           const char *dest_dir, int strip) {
  mkdirs(dest_dir);
  const char *pax_path = NULL;
  const char *pax_link = NULL;
  uint64_t pax_size = 0;
  bool has_pax_size = false;
  const char *gnu_longname = NULL;
  const char *gnu_longlink = NULL;

  size_t pos = 0;
  while (pos + 512 <= len) {
    const uint8_t *hdr = data + pos;
    pos += 512;
    if (tar_block_is_zero(hdr)) {
      if (pos + 512 <= len && tar_block_is_zero(data + pos))
        break;
      continue;
    }
    if (!tar_verify_checksum(hdr))
      fail("archive: invalid tar header checksum");

    const char typeflag = (char)hdr[156];
    uint64_t size = tar_parse_octal(hdr + 124, 12);
    if (has_pax_size && typeflag != 'x' && typeflag != 'g')
      size = pax_size;
    if (size > (uint64_t)(len - pos))
      fail("archive: truncated tar entry payload");
    const uint8_t *payload = data + pos;
    const uint64_t padded = (size + 511ULL) & ~511ULL;
    if (padded > (uint64_t)(len - pos))
      fail("archive: truncated tar entry padding");
    pos += (size_t)padded;

    if (typeflag == 'x') {
      parse_pax_records(payload, (size_t)size, &pax_path, &pax_link, &pax_size,
                        &has_pax_size);
      continue;
    }
    if (typeflag == 'g') {
      continue;
    }
    if (typeflag == 'L') {
      size_t n = (size_t)size;
      while (n > 0 && payload[n - 1] == '\0')
        --n;
      gnu_longname = slice((const char *)payload, n);
      continue;
    }
    if (typeflag == 'K') {
      size_t n = (size_t)size;
      while (n > 0 && payload[n - 1] == '\0')
        --n;
      gnu_longlink = slice((const char *)payload, n);
      continue;
    }

    const char *raw_name = pax_path ? pax_path : gnu_longname;
    if (!raw_name) {
      const char *name_part = tar_cstr(hdr, 100);
      const char *prefix_part = tar_cstr(hdr + 345, 155);
      raw_name = *prefix_part ? format_string("{}/{}", prefix_part, name_part)
                              : name_part;
    }
    const char *raw_link =
        pax_link ? pax_link
                 : (gnu_longlink ? gnu_longlink : tar_cstr(hdr + 157, 100));
#ifndef _WIN32
    const int mode = (int)(tar_parse_octal(hdr + 100, 8) & 0777);
#endif

    pax_path = NULL;
    pax_link = NULL;
    pax_size = 0;
    has_pax_size = false;
    gnu_longname = NULL;
    gnu_longlink = NULL;

    bool skipped = false;
    const char *rel = sanitize_archive_path(raw_name, strip, &skipped);
    if (skipped)
      continue;
    const char *out_path = path(dest_dir, rel);
    if (!inside(dest_dir, out_path))
      failf("archive: path escapes destination: '{}'", raw_name);

    if (typeflag == '5' || typeflag == 'D') {
      mkdirs(out_path);
    } else if (typeflag == '2') {
      validate_symlink_target(dest_dir, out_path, raw_link);
      mkdirs(parent(out_path));
      if (path_exists(out_path))
        remove_tree(out_path);
      create_symlink(raw_link, out_path);
    } else if (typeflag == '0' || typeflag == '\0') {
      mkdirs(parent(out_path));
      write_file(out_path, (const char *)payload, (size_t)size);
#ifndef _WIN32
      if (mode != 0)
        chmod_file(out_path, mode);
#endif
    }
  }
}

/* ---- ZIP (PKZIP STORE + DEFLATE) ---- */

typedef struct {
  const char *name;
  uint32_t crc;
  uint32_t comp_size;
  uint32_t uncomp_size;
  uint32_t local_offset;
  uint32_t ext_attr;
  uint16_t method;
} ZipCdEntry;

static void pack_zip_buf(const PackList *list, ByteBuf *zip) {
  ZipCdEntry *cd = NULL;
  size_t cd_count = 0, cd_cap = 0;

  for (size_t i = 0; i < list->count; ++i) {
    const PackEntry *e = &list->items[i];
    const char *name =
        e->kind == ENTRY_DIR ? format_string("{}/", e->arc_path) : e->arc_path;
    const size_t nlen = strlen(name);
    if (nlen > 0xFFFFu)
      failf("fs pack: zip entry name too long: '{}'", name);

    const uint8_t *raw = NULL;
    size_t raw_len = 0;
    if (e->kind == ENTRY_FILE) {
      raw = (const uint8_t *)read_file(e->disk_path, &raw_len);
    } else if (e->kind == ENTRY_SYMLINK) {
      raw = (const uint8_t *)e->link_target;
      raw_len = strlen(e->link_target);
    }
    if (raw_len > 0xFFFFFFFFULL)
      failf("fs pack: file exceeds 4 GiB zip limit: '{}'", e->disk_path);

    const uint32_t crc = crc32_calc(raw ? raw : (const uint8_t *)"", raw_len);
    uint16_t method = 0;
    ByteBuf comp = {0};
    const uint8_t *payload = raw;
    size_t payload_len = raw_len;
    if (e->kind == ENTRY_FILE && raw_len > 32) {
      deflate_raw(raw, raw_len, &comp);
      if (comp.len < raw_len) {
        method = 8;
        payload = comp.data;
        payload_len = comp.len;
      }
    }
    if (zip->len > 0xFFFFFFFFULL)
      fail("fs pack: zip archive exceeds 4 GiB");

    const uint32_t local_off = (uint32_t)zip->len;
    const uint32_t unix_type = e->kind == ENTRY_DIR       ? 0040000u
                               : e->kind == ENTRY_SYMLINK ? 0120000u
                                                          : 0100000u;
    const uint32_t ext_attr =
        ((unix_type | (uint32_t)(e->mode & 0777)) << 16) |
        (e->kind == ENTRY_DIR ? 0x10u : 0u);

    buf_push_le32(zip, 0x04034B50u); /* local header signature */
    buf_push_le16(zip, 20u);         /* version needed: 2.0 */
    buf_push_le16(zip, 0x0800u);     /* UTF-8 filename flag */
    buf_push_le16(zip, method);
    buf_push_le16(zip, 0u); /* mod time */
    buf_push_le16(zip, 0u); /* mod date */
    buf_push_le32(zip, crc);
    buf_push_le32(zip, (uint32_t)payload_len);
    buf_push_le32(zip, (uint32_t)raw_len);
    buf_push_le16(zip, (uint16_t)nlen);
    buf_push_le16(zip, 0u); /* extra length */
    buf_push(zip, name, nlen);
    if (payload_len > 0)
      buf_push(zip, payload, payload_len);
    buf_free(&comp);

    cd = reserve(cd, cd_count + 1, &cd_cap, sizeof(*cd));
    cd[cd_count++] = (ZipCdEntry){name,
                                  crc,
                                  (uint32_t)payload_len,
                                  (uint32_t)raw_len,
                                  local_off,
                                  ext_attr,
                                  method};
  }

  if (zip->len > 0xFFFFFFFFULL || cd_count > 0xFFFFu)
    fail("fs pack: zip exceeds standard 32-bit central directory limits");
  const uint32_t cd_offset = (uint32_t)zip->len;
  for (size_t i = 0; i < cd_count; ++i) {
    const ZipCdEntry *e = &cd[i];
    const size_t nlen = strlen(e->name);
    buf_push_le32(zip, 0x02014B50u); /* central dir signature */
    buf_push_le16(zip, (3u << 8) | 20u); /* Unix + 2.0 */
    buf_push_le16(zip, 20u);
    buf_push_le16(zip, 0x0800u); /* UTF-8 */
    buf_push_le16(zip, e->method);
    buf_push_le16(zip, 0u);
    buf_push_le16(zip, 0u);
    buf_push_le32(zip, e->crc);
    buf_push_le32(zip, e->comp_size);
    buf_push_le32(zip, e->uncomp_size);
    buf_push_le16(zip, (uint16_t)nlen);
    buf_push_le16(zip, 0u); /* extra */
    buf_push_le16(zip, 0u); /* comment */
    buf_push_le16(zip, 0u); /* disk start */
    buf_push_le16(zip, 0u); /* internal attr */
    buf_push_le32(zip, e->ext_attr);
    buf_push_le32(zip, e->local_offset);
    buf_push(zip, e->name, nlen);
  }
  const uint32_t cd_size = (uint32_t)(zip->len - cd_offset);
  buf_push_le32(zip, 0x06054B50u); /* EOCD signature */
  buf_push_le16(zip, 0u);
  buf_push_le16(zip, 0u);
  buf_push_le16(zip, (uint16_t)cd_count);
  buf_push_le16(zip, (uint16_t)cd_count);
  buf_push_le32(zip, cd_size);
  buf_push_le32(zip, cd_offset);
  buf_push_le16(zip, 0u);
}

static void unpack_zip_buf(const uint8_t *data, size_t len,
                           const char *dest_dir, int strip) {
  if (len < 22)
    fail("archive: truncated zip archive");
  /* Locate EOCD (0x06054B50) scanning backwards up to 65557 bytes. */
  const size_t min_off = len > 65557 ? len - 65557 : 0;
  size_t eocd = SIZE_MAX;
  for (size_t i = len - 22;; --i) {
    if (rd_le32(data + i) == 0x06054B50u &&
        i + 22 + rd_le16(data + i + 20) == len) {
      eocd = i;
      break;
    }
    if (i == min_off)
      break;
  }
  if (eocd == SIZE_MAX)
    fail("archive: missing zip end-of-central-directory");

  const uint16_t entry_count = rd_le16(data + eocd + 10);
  const uint32_t cd_size = rd_le32(data + eocd + 12);
  const uint32_t cd_offset = rd_le32(data + eocd + 16);
  if ((uint64_t)cd_offset + (uint64_t)cd_size > len)
    fail("archive: corrupt zip central directory bounds");

  mkdirs(dest_dir);
  size_t pos = cd_offset;
  for (uint16_t idx = 0; idx < entry_count; ++idx) {
    if (pos + 46 > (size_t)cd_offset + cd_size ||
        rd_le32(data + pos) != 0x02014B50u)
      fail("archive: corrupt zip central directory entry");
    const uint16_t version_made = rd_le16(data + pos + 4);
    const uint16_t method = rd_le16(data + pos + 10);
    const uint32_t expected_crc = rd_le32(data + pos + 16);
    uint64_t comp_size = rd_le32(data + pos + 20);
    uint64_t uncomp_size = rd_le32(data + pos + 24);
    const uint16_t nlen = rd_le16(data + pos + 28);
    const uint16_t elen = rd_le16(data + pos + 30);
    const uint16_t clen = rd_le16(data + pos + 32);
    const uint32_t ext_attr = rd_le32(data + pos + 38);
    uint64_t local_off = rd_le32(data + pos + 42);
    if (pos + 46 + nlen + elen + clen > (size_t)cd_offset + cd_size)
      fail("archive: truncated zip central directory record");

    const char *raw_name = slice((const char *)data + pos + 46, nlen);
    /* Handle optional ZIP64 extra field (0x0001). */
    const uint8_t *extra = data + pos + 46 + nlen;
    for (size_t ep = 0; ep + 4 <= elen;) {
      const uint16_t tag = rd_le16(extra + ep);
      const uint16_t sz = rd_le16(extra + ep + 2);
      ep += 4;
      if (ep + sz > elen)
        break;
      if (tag == 0x0001u) {
        size_t o = 0;
        if (uncomp_size == 0xFFFFFFFFu && o + 8 <= sz) {
          uncomp_size = rd_le64(extra + ep + o);
          o += 8;
        }
        if (comp_size == 0xFFFFFFFFu && o + 8 <= sz) {
          comp_size = rd_le64(extra + ep + o);
          o += 8;
        }
        if (local_off == 0xFFFFFFFFu && o + 8 <= sz) {
          local_off = rd_le64(extra + ep + o);
          o += 8;
        }
      }
      ep += sz;
    }
    pos += 46 + nlen + elen + clen;

    const bool is_dir_entry = nlen > 0 && raw_name[nlen - 1] == '/';
    bool skipped = false;
    const char *rel = sanitize_archive_path(raw_name, strip, &skipped);
    if (skipped)
      continue;
    const char *out_path = path(dest_dir, rel);
    if (!inside(dest_dir, out_path))
      failf("archive: path escapes destination: '{}'", raw_name);

    if (is_dir_entry) {
      mkdirs(out_path);
      continue;
    }

    if (local_off + 30 > len || rd_le32(data + local_off) != 0x04034B50u)
      failf("archive: corrupt zip local header for '{}'", raw_name);
    const uint16_t l_nlen = rd_le16(data + local_off + 26);
    const uint16_t l_elen = rd_le16(data + local_off + 28);
    const uint64_t data_off = local_off + 30 + l_nlen + l_elen;
    if (data_off + comp_size > len)
      failf("archive: truncated zip entry '{}'", raw_name);

    ByteBuf decoded = {0};
    const uint8_t *payload = data + data_off;
    size_t payload_len = (size_t)comp_size;
    if (method == 0) {
      if (comp_size != uncomp_size)
        failf("archive: corrupt stored zip entry '{}'", raw_name);
    } else if (method == 8) {
      inflate_raw(data + data_off, (size_t)comp_size, &decoded);
      payload = decoded.data;
      payload_len = decoded.len;
    } else {
      failf("archive: unsupported zip compression method {} for '{}'", method,
            raw_name);
    }
    if (payload_len != uncomp_size ||
        crc32_calc(payload ? payload : (const uint8_t *)"", payload_len) !=
            expected_crc) {
      buf_free(&decoded);
      failf("archive: zip checksum or size mismatch for '{}'", raw_name);
    }

    const uint8_t creator_os = (uint8_t)(version_made >> 8);
    const uint32_t unix_mode = creator_os == 3 ? (ext_attr >> 16) : 0;
    const bool is_symlink = (unix_mode & 0170000u) == 0120000u;
    mkdirs(parent(out_path));
    if (is_symlink) {
      const char *target = slice((const char *)payload, payload_len);
      validate_symlink_target(dest_dir, out_path, target);
      if (path_exists(out_path))
        remove_tree(out_path);
      create_symlink(target, out_path);
    } else {
      write_file(out_path, (const char *)payload, payload_len);
#ifndef _WIN32
      const int perm = (int)(unix_mode & 0777u);
      if (perm != 0)
        chmod_file(out_path, perm);
#endif
    }
    buf_free(&decoded);
  }
}

/* ---- Format detection & CLI entrypoints ---- */

typedef enum {
  ARC_TAR,
  ARC_TAR_ZST,
  ARC_TAR_GZ,
  ARC_ZIP
} ArchiveFormat;

static ArchiveFormat parse_format_name(const char *fmt) {
  if (same(fmt, "tar"))
    return ARC_TAR;
  if (same(fmt, "tar.zst") || same(fmt, "tzst") || same(fmt, "zst"))
    return ARC_TAR_ZST;
  if (same(fmt, "tar.gz") || same(fmt, "tgz") || same(fmt, "gz"))
    return ARC_TAR_GZ;
  if (same(fmt, "zip"))
    return ARC_ZIP;
  failf("fs pack: unknown archive format '{}' (expected tar, tar.zst, tar.gz, "
        "or zip)",
        fmt);
}

static ArchiveFormat detect_format_by_name(const char *file) {
  if (ends(file, ".tar.zst") || ends(file, ".tzst"))
    return ARC_TAR_ZST;
  if (ends(file, ".tar.gz") || ends(file, ".tgz"))
    return ARC_TAR_GZ;
  if (ends(file, ".tar"))
    return ARC_TAR;
  if (ends(file, ".zip"))
    return ARC_ZIP;
  failf("fs pack: cannot infer archive format from '{}' (use --format or a "
        ".tar/.tar.zst/.tar.gz/.zip extension)",
        file);
}

static ArchiveFormat detect_format_by_magic(const uint8_t *data, size_t len,
                                            const char *file) {
  if (len >= 4 && data[0] == 0x28u && data[1] == 0xB5u && data[2] == 0x2Fu &&
      data[3] == 0xFDu)
    return ARC_TAR_ZST;
  if (len >= 2 && data[0] == 0x1Fu && data[1] == 0x8Bu)
    return ARC_TAR_GZ;
  if (len >= 4 && data[0] == 'P' && data[1] == 'K' &&
      ((data[2] == 0x03u && data[3] == 0x04u) ||
       (data[2] == 0x05u && data[3] == 0x06u)))
    return ARC_ZIP;
  if (len >= 512 && memcmp(data + 257, "ustar", 5) == 0)
    return ARC_TAR;
  return detect_format_by_name(file);
}

static int parse_int_arg(const char *text, const char *where) {
  if (!text || !*text)
    failf("{}: expected integer", where);
  char *end = NULL;
  long v = strtol(text, &end, 10);
  if (!end || *end || v < INT_MIN || v > INT_MAX)
    failf("{}: invalid integer '{}'", where, text);
  return (int)v;
}

int run_fs_zstd_command(int count, char **args, bool decompress) {
  int level = 0;
  int i = 1;
  for (; i < count; ++i) {
    if (same(args[i], "--")) {
      ++i;
      break;
    }
    if (!decompress && (same(args[i], "-l") || same(args[i], "--level"))) {
      if (i + 1 >= count)
        fail("fs zstd: missing value for --level");
      level = parse_int_arg(args[++i], "fs zstd --level");
    } else if (!decompress && starts(args[i], "--level=")) {
      level = parse_int_arg(args[i] + 8, "fs zstd --level");
    } else if (starts(args[i], "-")) {
      failf("fs {}: unknown option '{}'", decompress ? "unzstd" : "zstd",
            args[i]);
    } else {
      break;
    }
  }
  if (count - i != 2)
    failf("fs {}: expected SRC DST", decompress ? "unzstd" : "zstd");
  const char *base = cwd();
  const char *src = path(base, args[i]);
  const char *dst = path(base, args[i + 1]);
  size_t src_len = 0;
  const uint8_t *src_data = (const uint8_t *)read_file(src, &src_len);
  ByteBuf out = {0};
  if (decompress)
    zstd_decompress_buf(src_data, src_len, &out);
  else
    zstd_compress_buf(src_data, src_len, level, &out);
  mkdirs(parent(dst));
  write_file(dst, (const char *)(out.data ? out.data : (const uint8_t *)""),
             out.len);
  buf_free(&out);
  return EXIT_SUCCESS;
}

int run_fs_pack_command(int count, char **args) {
  const char *fmt_name = NULL;
  const char *pack_cwd = NULL;
  int level = 0;
  int i = 1;
  for (; i < count; ++i) {
    if (same(args[i], "--")) {
      ++i;
      break;
    }
    if (same(args[i], "--format") || same(args[i], "-f")) {
      if (i + 1 >= count)
        fail("fs pack: missing value for --format");
      fmt_name = args[++i];
    } else if (starts(args[i], "--format=")) {
      fmt_name = args[i] + 9;
    } else if (same(args[i], "--cwd") || same(args[i], "-C")) {
      if (i + 1 >= count)
        fail("fs pack: missing value for --cwd");
      pack_cwd = args[++i];
    } else if (starts(args[i], "--cwd=")) {
      pack_cwd = args[i] + 6;
    } else if (same(args[i], "--level") || same(args[i], "-l")) {
      if (i + 1 >= count)
        fail("fs pack: missing value for --level");
      level = parse_int_arg(args[++i], "fs pack --level");
    } else if (starts(args[i], "--level=")) {
      level = parse_int_arg(args[i] + 8, "fs pack --level");
    } else if (same(args[i], "--zstd") || same(args[i], "-z")) {
      fmt_name = "tar.zst";
    } else if (starts(args[i], "-")) {
      failf("fs pack: unknown option '{}'", args[i]);
    } else {
      break;
    }
  }
  if (count - i < 2)
    fail("fs pack: expected ARCHIVE PATH...");
  const char *base = cwd();
  const char *archive = path(base, args[i]);
  const char *input_base = pack_cwd ? path(base, pack_cwd) : base;
  const ArchiveFormat fmt =
      fmt_name ? parse_format_name(fmt_name) : detect_format_by_name(archive);

  PackList entries = {0};
  for (int j = i + 1; j < count; ++j) {
    const char *raw_in = args[j];
    const char *disk = path(input_base, raw_in);
    const char *arc = NULL;
    if (inside(input_base, disk) && !same(input_base, disk)) {
      const char *rel = disk + strlen(input_base);
      while (*rel == '/')
        ++rel;
      arc = rel;
    } else {
      arc = filename(disk);
    }
    bool skipped = false;
    arc = sanitize_archive_path(arc, 0, &skipped);
    if (skipped)
      failf("fs pack: invalid archive entry path '{}'", raw_in);
    collect_pack_entries(&entries, disk, arc);
  }

  ByteBuf out = {0};
  if (fmt == ARC_ZIP) {
    pack_zip_buf(&entries, &out);
  } else {
    ByteBuf tar = {0};
    pack_tar_buf(&entries, &tar);
    if (fmt == ARC_TAR) {
      out = tar;
      tar = (ByteBuf){0};
    } else if (fmt == ARC_TAR_ZST) {
      zstd_compress_buf(tar.data, tar.len, level, &out);
    } else {
      gzip_compress_buf(tar.data, tar.len, &out);
    }
    buf_free(&tar);
  }
  mkdirs(parent(archive));
  write_file(archive, (const char *)(out.data ? out.data : (const uint8_t *)""),
             out.len);
  buf_free(&out);
  return EXIT_SUCCESS;
}

int run_fs_unpack_command(int count, char **args) {
  int strip = 0;
  int i = 1;
  for (; i < count; ++i) {
    if (same(args[i], "--")) {
      ++i;
      break;
    }
    if (same(args[i], "--strip")) {
      if (i + 1 >= count)
        fail("fs unpack: missing value for --strip");
      strip = parse_int_arg(args[++i], "fs unpack --strip");
      if (strip < 0)
        fail("fs unpack: --strip must be nonnegative");
    } else if (starts(args[i], "--strip=")) {
      strip = parse_int_arg(args[i] + 8, "fs unpack --strip");
      if (strip < 0)
        fail("fs unpack: --strip must be nonnegative");
    } else if (starts(args[i], "-")) {
      failf("fs unpack: unknown option '{}'", args[i]);
    } else {
      break;
    }
  }
  if (count - i != 2)
    fail("fs unpack: expected ARCHIVE DEST_DIR");
  const char *base = cwd();
  const char *archive = path(base, args[i]);
  const char *dest = path(base, args[i + 1]);
  size_t len = 0;
  const uint8_t *data = (const uint8_t *)read_file(archive, &len);
  const ArchiveFormat fmt = detect_format_by_magic(data, len, archive);

  if (fmt == ARC_ZIP) {
    unpack_zip_buf(data, len, dest, strip);
  } else if (fmt == ARC_TAR) {
    unpack_tar_buf(data, len, dest, strip);
  } else {
    ByteBuf tar = {0};
    if (fmt == ARC_TAR_ZST)
      zstd_decompress_buf(data, len, &tar);
    else
      gzip_decompress_buf(data, len, &tar);
    unpack_tar_buf(tar.data, tar.len, dest, strip);
    buf_free(&tar);
  }
  return EXIT_SUCCESS;
}
