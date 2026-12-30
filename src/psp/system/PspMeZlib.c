/*
 * Pure-C RFC 1950 (zlib) + RFC 1951 (DEFLATE) inflater for PSP Media Engine.
 *
 * Strict ME constraints:
 *  - Zero libc calls (no malloc, no memcpy, no memset, no printf).
 *  - Zero VFPU / floating-point usage.
 *  - Zero sce* syscalls.
 *  - All Huffman tables live on stack (< 3 KB -> stays in ME 16 KB L1 D-cache).
 *  - Full Adler-32 verification before returning success (0).
 *  - Compile with -O2 -G0 -fno-pic -fno-tree-loop-distribute-patterns.
 */

#ifdef PSP_PLATFORM

#include <stdint.h>

#define ZME_MAXBITS   15
#define ZME_MAXLCODES 286
#define ZME_MAXDCODES 30
#define ZME_MAXCODES  (ZME_MAXLCODES + ZME_MAXDCODES)
#define ZME_FIXLCODES 288

typedef struct ZmeHuff
{
    uint16_t count[ZME_MAXBITS + 1];
    uint16_t symbol[ZME_FIXLCODES];
} ZmeHuff;

typedef struct ZmeState
{
    const uint8_t* in;
    uint32_t inPos;
    uint32_t inEnd;
    uint32_t bitBuf;
    int      bitCnt;

    uint8_t* out;
    uint32_t outPos;
    uint32_t outCap;
} ZmeState;

static inline int zmeBits(ZmeState* s, int need, uint32_t* outVal)
{
    uint32_t val = s->bitBuf;
    while (s->bitCnt < need)
    {
        if (s->inPos >= s->inEnd)
            return -1;
        val |= ((uint32_t)s->in[s->inPos++]) << s->bitCnt;
        s->bitCnt += 8;
    }
    s->bitBuf = val >> need;
    s->bitCnt -= need;
    *outVal = val & ((1u << need) - 1u);
    return 0;
}

static int zmeBuildHuff(ZmeHuff* h, const int16_t* lengths, int n)
{
    int offs[ZME_MAXBITS + 1];
    int len;
    int sym;
    int left;

    for (len = 0; len <= ZME_MAXBITS; ++len)
        h->count[len] = 0;

    for (sym = 0; sym < n; ++sym)
    {
        const int l = lengths[sym];
        if (l < 0 || l > ZME_MAXBITS)
            return -2;
        h->count[l]++;
    }

    if (h->count[0] == n)
        return 0;

    left = 1;
    for (len = 1; len <= ZME_MAXBITS; ++len)
    {
        left <<= 1;
        left -= (int)h->count[len];
        if (left < 0)
            return -3;
    }

    offs[1] = 0;
    for (len = 1; len < ZME_MAXBITS; ++len)
        offs[len + 1] = offs[len] + (int)h->count[len];

    for (sym = 0; sym < n; ++sym)
    {
        const int l = lengths[sym];
        if (l != 0)
            h->symbol[offs[l]++] = (uint16_t)sym;
    }
    return left;
}

static int zmeDecode(ZmeState* s, const ZmeHuff* h, int* outSym)
{
    int len;
    int code = 0;
    int first = 0;
    int index = 0;
    uint32_t bitBuf = s->bitBuf;
    int bitCnt = s->bitCnt;

    for (len = 1; len <= ZME_MAXBITS; ++len)
    {
        if (bitCnt == 0)
        {
            if (s->inPos >= s->inEnd)
                return -1;
            bitBuf = (uint32_t)s->in[s->inPos++];
            bitCnt = 8;
        }
        code |= (int)(bitBuf & 1u);
        bitBuf >>= 1;
        --bitCnt;

        const int count = (int)h->count[len];
        if (code - count < first)
        {
            s->bitBuf = bitBuf;
            s->bitCnt = bitCnt;
            *outSym = (int)h->symbol[index + (code - first)];
            return 0;
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -4;
}

static int zmeCodes(ZmeState* s, const ZmeHuff* lencode, const ZmeHuff* distcode)
{
    static const uint16_t kLenBase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t kLenExt[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const uint16_t kDistBase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
        8193, 12289, 16385, 24577
    };
    static const uint8_t kDistExt[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };

    for (;;)
    {
        int sym = 0;
        if (zmeDecode(s, lencode, &sym) != 0)
            return -5;

        if (sym < 256)
        {
            if (s->outPos >= s->outCap)
                return -6;
            s->out[s->outPos++] = (uint8_t)sym;
        }
        else if (sym == 256)
        {
            return 0;
        }
        else
        {
            const int li = sym - 257;
            if (li < 0 || li >= 29)
                return -5;
            uint32_t extra = 0;
            if (kLenExt[li] > 0 && zmeBits(s, (int)kLenExt[li], &extra) != 0)
                return -1;
            const uint32_t matchLen = (uint32_t)kLenBase[li] + extra;

            int dsym = 0;
            if (zmeDecode(s, distcode, &dsym) != 0)
                return -5;
            if (dsym < 0 || dsym >= 30)
                return -5;
            uint32_t dextra = 0;
            if (kDistExt[dsym] > 0 && zmeBits(s, (int)kDistExt[dsym], &dextra) != 0)
                return -1;
            const uint32_t dist = (uint32_t)kDistBase[dsym] + dextra;

            if (dist == 0 || dist > s->outPos)
                return -7;
            if (s->outPos + matchLen > s->outCap)
                return -6;

            uint32_t copySrc = s->outPos - dist;
            uint32_t copyDst = s->outPos;
            uint32_t k;
            for (k = 0; k < matchLen; ++k)
                s->out[copyDst + k] = s->out[copySrc + k];
            s->outPos += matchLen;
        }
    }
}

static int zmeStored(ZmeState* s)
{
    uint32_t len, nlen;
    uint32_t i;

    s->bitBuf = 0;
    s->bitCnt = 0;

    if (s->inPos + 4u > s->inEnd)
        return -1;
    len = (uint32_t)s->in[s->inPos] | ((uint32_t)s->in[s->inPos + 1] << 8);
    nlen = (uint32_t)s->in[s->inPos + 2] | ((uint32_t)s->in[s->inPos + 3] << 8);
    s->inPos += 4u;

    if ((len ^ 0xFFFFu) != nlen)
        return -8;
    if (s->inPos + len > s->inEnd)
        return -1;
    if (s->outPos + len > s->outCap)
        return -6;

    for (i = 0; i < len; ++i)
        s->out[s->outPos + i] = s->in[s->inPos + i];
    s->inPos += len;
    s->outPos += len;
    return 0;
}

static int zmeFixed(ZmeState* s)
{
    int16_t lengths[ZME_FIXLCODES];
    ZmeHuff lencode;
    ZmeHuff distcode;
    int i;

    for (i = 0; i < 144; ++i) lengths[i] = 8;
    for (; i < 256; ++i)      lengths[i] = 9;
    for (; i < 280; ++i)      lengths[i] = 7;
    for (; i < 288; ++i)      lengths[i] = 8;
    if (zmeBuildHuff(&lencode, lengths, ZME_FIXLCODES) < 0)
        return -3;

    for (i = 0; i < ZME_MAXDCODES; ++i) lengths[i] = 5;
    if (zmeBuildHuff(&distcode, lengths, ZME_MAXDCODES) < 0)
        return -3;

    return zmeCodes(s, &lencode, &distcode);
}

static int zmeDynamic(ZmeState* s)
{
    static const uint8_t kOrder[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };
    uint32_t v;
    int nlen, ndist, ncode;
    int16_t lengths[ZME_MAXCODES];
    ZmeHuff lencode;
    ZmeHuff distcode;
    int i, idx;

    if (zmeBits(s, 5, &v) != 0) return -1;
    nlen = (int)v + 257;
    if (zmeBits(s, 5, &v) != 0) return -1;
    ndist = (int)v + 1;
    if (zmeBits(s, 4, &v) != 0) return -1;
    ncode = (int)v + 4;
    if (nlen > ZME_MAXLCODES || ndist > ZME_MAXDCODES)
        return -3;

    for (i = 0; i < 19; ++i)
        lengths[i] = 0;
    for (i = 0; i < ncode; ++i)
    {
        if (zmeBits(s, 3, &v) != 0) return -1;
        lengths[kOrder[i]] = (int16_t)v;
    }
    if (zmeBuildHuff(&lencode, lengths, 19) != 0)
        return -3;

    idx = 0;
    while (idx < nlen + ndist)
    {
        int sym = 0;
        if (zmeDecode(s, &lencode, &sym) != 0)
            return -5;
        if (sym < 16)
        {
            lengths[idx++] = (int16_t)sym;
        }
        else
        {
            int16_t fillLen = 0;
            int rep = 0;
            if (sym == 16)
            {
                if (idx == 0) return -3;
                if (zmeBits(s, 2, &v) != 0) return -1;
                fillLen = lengths[idx - 1];
                rep = 3 + (int)v;
            }
            else if (sym == 17)
            {
                if (zmeBits(s, 3, &v) != 0) return -1;
                rep = 3 + (int)v;
            }
            else if (sym == 18)
            {
                if (zmeBits(s, 7, &v) != 0) return -1;
                rep = 11 + (int)v;
            }
            else
            {
                return -3;
            }
            if (idx + rep > nlen + ndist)
                return -3;
            while (rep-- > 0)
                lengths[idx++] = fillLen;
        }
    }

    if (lengths[256] == 0)
        return -3;

    if (zmeBuildHuff(&lencode, lengths, nlen) < 0)
        return -3;
    if (zmeBuildHuff(&distcode, lengths + nlen, ndist) < 0)
        return -3;

    return zmeCodes(s, &lencode, &distcode);
}

static uint32_t zmeAdler32(const uint8_t* data, uint32_t len)
{
    uint32_t s1 = 1u;
    uint32_t s2 = 0u;
    uint32_t i = 0u;
    while (len > 0u)
    {
        uint32_t chunk = len > 5552u ? 5552u : len;
        len -= chunk;
        while (chunk-- > 0u)
        {
            s1 += (uint32_t)data[i++];
            s2 += s1;
        }
        s1 %= 65521u;
        s2 %= 65521u;
    }
    return (s2 << 16) | s1;
}

int pspMeInflateZlibKernel(const uint8_t* src, uint32_t srcLen,
                           uint8_t* dst, uint32_t dstCap, uint32_t* outLen)
{
    ZmeState st;
    uint32_t bfinal = 0;
    uint32_t btype = 0;
    uint32_t expectedAdler;
    uint32_t actualAdler;

    if (!src || !dst || !outLen || srcLen < 6u)
        return -1;

    /* RFC 1950 zlib header validation */
    {
        const uint8_t cmf = src[0];
        const uint8_t flg = src[1];
        if ((cmf & 0x0Fu) != 8u)
            return -2;
        if ((cmf >> 4) > 7u)
            return -2;
        if ((((uint32_t)cmf << 8) | (uint32_t)flg) % 31u != 0u)
            return -2;
        if ((flg & 0x20u) != 0u)
            return -2; /* preset dictionary unsupported -> SC fallback */
    }

    st.in = src;
    st.inPos = 2u;
    st.inEnd = srcLen - 4u;
    st.bitBuf = 0u;
    st.bitCnt = 0;
    st.out = dst;
    st.outPos = 0u;
    st.outCap = dstCap;

    do
    {
        int rc;
        if (zmeBits(&st, 1, &bfinal) != 0)
            return -1;
        if (zmeBits(&st, 2, &btype) != 0)
            return -1;
        if (btype == 0u)
            rc = zmeStored(&st);
        else if (btype == 1u)
            rc = zmeFixed(&st);
        else if (btype == 2u)
            rc = zmeDynamic(&st);
        else
            return -4;
        if (rc != 0)
            return rc;
    } while (!bfinal);

    expectedAdler = ((uint32_t)src[srcLen - 4u] << 24)
                  | ((uint32_t)src[srcLen - 3u] << 16)
                  | ((uint32_t)src[srcLen - 2u] << 8)
                  | ((uint32_t)src[srcLen - 1u]);
    actualAdler = zmeAdler32(dst, st.outPos);
    if (actualAdler != expectedAdler)
        return -9;

    *outLen = st.outPos;
    return 0;
}


/* -------------------------------------------------------------------------- */
/* Pure-C RFC 1950/1951 Fixed-Huffman LZ77 Zlib Deflater for PSP Media Engine */
/* Zero malloc, zero VFPU, zero sce* calls; 100% compatible with standard     */
/* zlib inflate / Java Minecraft RegionFile.                                  */
/* -------------------------------------------------------------------------- */

typedef struct MeBitWriter
{
    uint8_t* dst;
    uint32_t cap;
    uint32_t pos;
    uint32_t bitBuf;
    int      bitCount;
    int      overflow;
} MeBitWriter;

static inline void meBwPutBits(MeBitWriter* bw, uint32_t bits, int count)
{
    bw->bitBuf |= (bits << bw->bitCount);
    bw->bitCount += count;
    while (bw->bitCount >= 8)
    {
        if (bw->pos >= bw->cap)
        {
            bw->overflow = 1;
            bw->bitCount = 0;
            return;
        }
        bw->dst[bw->pos++] = (uint8_t)(bw->bitBuf & 0xFFu);
        bw->bitBuf >>= 8;
        bw->bitCount -= 8;
    }
}

static inline uint32_t meRevBits(uint32_t v, int n)
{
    uint32_t r = 0;
    int i;
    for (i = 0; i < n; ++i)
    {
        r = (r << 1) | (v & 1u);
        v >>= 1;
    }
    return r;
}

static inline void meBwPutFixedLitLen(MeBitWriter* bw, uint32_t sym)
{
    if (sym <= 143u)
        meBwPutBits(bw, meRevBits(0x30u + sym, 8), 8);
    else if (sym <= 255u)
        meBwPutBits(bw, meRevBits(0x190u + (sym - 144u), 9), 9);
    else if (sym <= 279u)
        meBwPutBits(bw, meRevBits(sym - 256u, 7), 7);
    else
        meBwPutBits(bw, meRevBits(0xC0u + (sym - 280u), 8), 8);
}

static inline void meBwPutFixedDist(MeBitWriter* bw, uint32_t dcode)
{
    meBwPutBits(bw, meRevBits(dcode, 5), 5);
}

static uint32_t meAdler32(const uint8_t* data, uint32_t len)
{
    uint32_t a = 1u, b = 0u;
    uint32_t i = 0u;
    while (i < len)
    {
        uint32_t chunk = len - i;
        if (chunk > 5552u) chunk = 5552u;
        uint32_t end = i + chunk;
        for (; i < end; ++i)
        {
            a += data[i];
            b += a;
        }
        a %= 65521u;
        b %= 65521u;
    }
    return (b << 16) | a;
}

#define ME_DEF_HASH_BITS 11
#define ME_DEF_HASH_SIZE (1u << ME_DEF_HASH_BITS)
#define ME_DEF_HASH_MASK (ME_DEF_HASH_SIZE - 1u)

static inline uint32_t meHash3(const uint8_t* p)
{
    uint32_t v = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
    return ((v * 2654435761u) >> (32 - ME_DEF_HASH_BITS)) & ME_DEF_HASH_MASK;
}

int pspMeDeflateZlibKernel(const uint8_t* src, uint32_t srcLen, uint8_t* dst, uint32_t dstCap, uint32_t* outLen)
{
    static const uint16_t kLenBase[29] = {
        3,4,5,6,7,8,9,10, 11,13,15,17, 19,23,27,31,
        35,43,51,59, 67,83,99,115, 131,163,195,227, 258
    };
    static const uint8_t kLenExtra[29] = {
        0,0,0,0,0,0,0,0, 1,1,1,1, 2,2,2,2,
        3,3,3,3, 4,4,4,4, 5,5,5,5, 0
    };
    static const uint16_t kDistBase[30] = {
        1,2,3,4, 5,7,9,13, 17,25,33,49, 65,97,129,193,
        257,385,513,769, 1025,1537,2049,3073, 4097,6145,8193,12289, 16385,24577
    };
    static const uint8_t kDistExtra[30] = {
        0,0,0,0, 1,1,2,2, 3,3,4,4, 5,5,6,6,
        7,7,8,8, 9,9,10,10, 11,11,12,12, 13,13
    };

    /* 4 KB static hash table in BSS (safe: ME runs 1 deflate job at a time). */
    static uint32_t s_head[ME_DEF_HASH_SIZE];
    MeBitWriter bw;
    uint32_t i;

    if (!src || !dst || !outLen || dstCap < 10u)
        return -1;

    /* Zlib header: CMF=0x78 (deflate, 32K window), FLG=0x01 (fast, valid check). */
    dst[0] = 0x78u;
    dst[1] = 0x01u;

    bw.dst = dst;
    bw.cap = dstCap - 4u; /* reserve 4 bytes for Adler-32 */
    bw.pos = 2u;
    bw.bitBuf = 0u;
    bw.bitCount = 0;
    bw.overflow = 0;

    /* BFINAL=1 (1 bit), BTYPE=01 fixed Huffman (2 bits) -> 0b011 = 3 */
    meBwPutBits(&bw, 3u, 3);

    for (i = 0; i < ME_DEF_HASH_SIZE; ++i)
        s_head[i] = 0xFFFFFFFFu;

    i = 0u;
    while (i < srcLen && !bw.overflow)
    {
        uint32_t bestLen = 0u;
        uint32_t bestDist = 0u;

        if (i + 3u <= srcLen)
        {
            const uint32_t h = meHash3(src + i);
            const uint32_t cand = s_head[h];
            s_head[h] = i;

            if (cand != 0xFFFFFFFFu && i > cand)
            {
                const uint32_t dist = i - cand;
                if (dist <= 32768u &&
                    src[cand] == src[i] &&
                    src[cand + 1u] == src[i + 1u] &&
                    src[cand + 2u] == src[i + 2u])
                {
                    uint32_t maxL = srcLen - i;
                    if (maxL > 258u) maxL = 258u;
                    uint32_t m = 3u;
                    while (m < maxL && src[cand + m] == src[i + m])
                        ++m;
                    bestLen = m;
                    bestDist = dist;
                }
            }
        }

        if (bestLen >= 3u)
        {
            uint32_t lc = 0u;
            while (lc < 28u && bestLen >= kLenBase[lc + 1u])
                ++lc;
            meBwPutFixedLitLen(&bw, 257u + lc);
            if (kLenExtra[lc] > 0u)
                meBwPutBits(&bw, bestLen - kLenBase[lc], kLenExtra[lc]);

            uint32_t dc = 0u;
            while (dc < 29u && bestDist >= kDistBase[dc + 1u])
                ++dc;
            meBwPutFixedDist(&bw, dc);
            if (kDistExtra[dc] > 0u)
                meBwPutBits(&bw, bestDist - kDistBase[dc], kDistExtra[dc]);

            /* Insert skipped positions into hash table for better compression ratio */
            if (bestLen <= 16u)
            {
                uint32_t k;
                for (k = 1u; k < bestLen && (i + k + 3u) <= srcLen; ++k)
                    s_head[meHash3(src + i + k)] = i + k;
            }
            i += bestLen;
        }
        else
        {
            meBwPutFixedLitLen(&bw, src[i]);
            ++i;
        }
    }

    /* End-of-block symbol (256) */
    meBwPutFixedLitLen(&bw, 256u);
    if (bw.bitCount > 0)
        meBwPutBits(&bw, 0u, 8 - bw.bitCount);

    if (bw.overflow || bw.pos + 4u > dstCap)
        return -2;

    const uint32_t adler = meAdler32(src, srcLen);
    dst[bw.pos++] = (uint8_t)((adler >> 24) & 0xFFu);
    dst[bw.pos++] = (uint8_t)((adler >> 16) & 0xFFu);
    dst[bw.pos++] = (uint8_t)((adler >> 8) & 0xFFu);
    dst[bw.pos++] = (uint8_t)(adler & 0xFFu);
    *outLen = bw.pos;
    return 0;
}

#endif /* PSP_PLATFORM */
