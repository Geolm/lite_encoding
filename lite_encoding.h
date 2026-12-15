/*

zlib License

(C) 2026 Geolm

This software is provided 'as-is', without any express or implied
warranty.  In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

1. The origin of this software must not be misrepresented; you must not
   claim that you wrote the original software. If you use this software
   in a product, an acknowledgment in the product documentation would be
   appreciated but is not required.
2. Altered source versions must be plainly marked as such, and must not be
   misrepresented as being the original software.
3. This notice may not be removed or altered from any source distribution.

*/


/*

Lite Encoding Library

A high-performance, adaptive entropy coding library designed for 
real-time compression tasks (e.g., texture transcoding, delta signaling).

  - Backend: Adaptive Rice-Golomb Coder
        Maps integers to variable-length bitstrings. The 'k' parameter 
        adapts dynamically via a "soft-trend" mechanism to track changes 
        in data magnitude without oscillating.
 
  - Frontend: MTF (Move-To-Front) Alphabet
        Maps 8-bit symbols to Rice indices. Uses a low-pass filter (index/2) 
        during promotion to prevent high-frequency jitter in the alphabet 
        ranking, ensuring stability in textures with localized noise.

  - Static model : user provides an histogram and the best k is computed,
        choosing Rice or Go3 coding per model when it minimizes the bit count.

  - Soft K adaptation
        Updates k after LE_K_TREND_THRESHOLD consecutive change signals.

  - Bitstream: 64-bit Reservoir
        Provides fast bit-level I/O by buffering data into a 64-bit word, 
        reducing the frequency of byte-level memory access.

USAGE:
 - Use le_encode_symbol() for data with categorical redundancy (repeated patterns).
 - Use le_encode_delta() for small numerical offset or delta.
 - Use le_encode_literal() for small numbers
 - You can create/use as many model as you want, it's better to specialize model on specific data
 - Test the status of the stream after encoding and decoding to catch errors
 */


#ifndef LITE_ENCODING_H
#define LITE_ENCODING_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdbool.h>
#include <assert.h>

#define LE_ALPHABET_SIZE (256U)
#define LE_K_TREND_THRESHOLD (12)
#define LE_Q_ESCAPE_SIZE (10)
#define LE_MAX_K (8)
#define LE_MAX_GO3_K (6)
#define LE_K_GOLOMB3 (1U << 6)
#define LE_K_PARAM_MASK (0x0fU)
#ifdef _MSC_VER
    #include <intrin.h>
    #pragma intrinsic(_BitScanForward64)
    static inline uint32_t le_ctz64(uint64_t mask)
    {
        unsigned long index;
        _BitScanForward64(&index, mask);
        return (uint32_t)index;
    }
#else
    #define le_ctz64(mask) (uint32_t)__builtin_ctzll(mask)
#endif

static const uint8_t q_escape_for_k[LE_Q_ESCAPE_SIZE] = {4, 4, 4, 4, 4, 4, 4, 255, 255, 255};

typedef enum le_status
{
    LE_OK = 0,
    LE_BUFFER_OVERRUN = -1
} le_status;

enum le_mode
{
    le_mode_idle,
    le_mode_encode,
    le_mode_decode
};

typedef struct le_stream
{
    uint8_t* buffer;
    size_t position;
    size_t size;

    uint64_t bit_reservoir;
    uint32_t bits_available;

    enum le_mode mode;
    le_status status;
} le_stream;

typedef struct le_model
{
    uint8_t alphabet[LE_ALPHABET_SIZE];
    uint8_t index[LE_ALPHABET_SIZE];
    uint8_t k;  // rice k-value, or LE_K_GOLOMB3 | k for static Go3 models
    uint8_t q_escape;
    int8_t k_trend;
    uint16_t num_symbols;
    bool is_static;
} le_model;

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_refill(le_stream* s)
{
    // pull bytes into the reservoir until it's full enough for any standard read. The byte sequence is
    // the one of a byte-at-a-time refill (same count, same order, same stop condition, so a corrupted
    // stream overruns identically), fetched 4 bytes at a time while at least 4 remain
    while (s->bits_available <= 56 && s->position < s->size)
    {
        // bytes the byte-at-a-time loop would add before bits_available exceeds 56, clamped to the buffer;
        // bits_available + 8 * take <= 64 holds by the take formula, the reservoir never overflows
        uint32_t take = ((uint32_t)(56 - s->bits_available) >> 3) + 1;
        uint32_t have = (uint32_t)(s->size - s->position);
        if (take > have)
            take = have;

        while (take >= 4)
        {
            uint32_t word;
            memcpy(&word, &s->buffer[s->position], sizeof(word));
            s->bit_reservoir |= (uint64_t)word << s->bits_available;
            s->bits_available += 32;
            s->position += 4;
            take -= 4;
        }

        while (take > 0)
        {
            s->bit_reservoir |= ((uint64_t)s->buffer[s->position]) << s->bits_available;
            s->bits_available += 8;
            s->position++;
            take--;
        }
    }
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_flush(le_stream* s)
{
    while (s->bits_available >= 8)
    {
        if (s->position >= s->size)
        {
            s->status = LE_BUFFER_OVERRUN;
            return;
        }
        s->buffer[s->position] = (uint8_t)(s->bit_reservoir & 0xFF);
        s->bit_reservoir >>= 8;
        s->bits_available -= 8;
        s->position++;
    }
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_init(le_stream *s, void* buffer, size_t size)
{
    s->buffer = (uint8_t*)buffer;
    s->size = size;
    s->position = 0;
    s->bit_reservoir = 0;
    s->bits_available = 0;
    s->mode = le_mode_idle;
    s->status = LE_OK;
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_begin_encode(le_stream* s)
{
    s->position = 0;
    s->bit_reservoir = 0;
    s->bits_available = 0;
    s->mode = le_mode_encode;
    s->status = LE_OK;
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline size_t le_end_encode(le_stream* s)
{
    if (s->status != LE_OK) 
        return 0;

    size_t bytes_to_write = (s->bits_available + 7) / 8;
    if (s->position + bytes_to_write > s->size)
    {
        s->status = LE_BUFFER_OVERRUN;
        return 0;
    }

    while (s->bits_available > 0)
    {
        s->buffer[s->position] = (uint8_t)(s->bit_reservoir & 0xFF);
        s->bit_reservoir >>= 8;
        s->position++;
        
        if (s->bits_available > 8)
            s->bits_available -= 8;
        else
            s->bits_available = 0;
    }

    s->mode = le_mode_idle;
    return s->position;
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_begin_decode(le_stream* s)
{
    s->position = 0;
    s->bit_reservoir = 0;
    s->bits_available = 0;
    s->mode = le_mode_decode;
    s->status = LE_OK;
    le_refill(s);
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_end_decode(le_stream* s)
{
    s->mode = le_mode_idle;
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_write_bits(le_stream* s, uint64_t data, uint8_t num_bits)
{
    // past an overrun the reservoir is frozen: without this guard bits_available would grow
    // without bound and the shift below would be undefined
    if (s->status != LE_OK)
        return;

    s->bit_reservoir |= (data & ((1ULL << num_bits) - 1ULL)) << s->bits_available;
    s->bits_available += num_bits;
    if (s->bits_available >= 32)
        le_flush(s);
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline uint8_t le_read_bits(le_stream* s, uint8_t num_bits)
{
    if (s->bits_available < num_bits)
    {
        le_refill(s);
        if (s->bits_available < num_bits) 
        {
            s->status = LE_BUFFER_OVERRUN;
            return 0; 
        }
    }

    uint8_t value = (uint8_t)(s->bit_reservoir & ((1U << num_bits) - 1U));
    s->bit_reservoir >>= num_bits;
    s->bits_available -= num_bits;
    return value;
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_write_byte(le_stream* s, uint8_t value)
{
    if (s->status != LE_OK)
        return;

    s->bit_reservoir |= ((uint64_t)value << s->bits_available);
    s->bits_available += 8;
    if (s->bits_available >= 32)
        le_flush(s);
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline uint8_t le_read_byte(le_stream* s)
{
    if (s->bits_available < 8)
        le_refill(s);

    if (s->bits_available < 8) 
    {
        s->status = LE_BUFFER_OVERRUN;
        return 0; 
    }

    uint8_t value = (uint8_t)(s->bit_reservoir & 0xFF);
    s->bit_reservoir >>= 8;
    s->bits_available -= 8;
    return value;
}


// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_dynamic_model_init(le_model *model)
{
    for(uint32_t i=0; i<LE_ALPHABET_SIZE; ++i)
    {
        model->alphabet[i] = i;
        model->index[i] = i;
    }

    model->k = 2;
    model->k_trend = 0;
    model->is_static = false;
    model->num_symbols = (uint16_t) LE_ALPHABET_SIZE;
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_static_model_init(le_model *model, const uint32_t* histogram, uint32_t num_symbols)
{
    assert(num_symbols && num_symbols <= LE_ALPHABET_SIZE);

    typedef struct 
    {
        uint8_t symbol;
        uint32_t count;
    } le_sym_freq;

    le_sym_freq freq_table[LE_ALPHABET_SIZE];
    for (uint32_t i = 0; i < LE_ALPHABET_SIZE; ++i)
    {
        freq_table[i].symbol = (uint8_t)i;
        freq_table[i].count = (i < num_symbols && histogram) ? histogram[i] : 0;
    }

    for (uint32_t i = 1; i < LE_ALPHABET_SIZE; ++i)
    {
        le_sym_freq key = freq_table[i];
        int32_t j = (int32_t)i - 1;

        while (j >= 0 && (freq_table[j].count < key.count || 
              (freq_table[j].count == key.count && freq_table[j].symbol > key.symbol)))
        {
            freq_table[j + 1] = freq_table[j];
            j--;
        }
        freq_table[j + 1] = key;
    }

    for (uint32_t i = 0; i < LE_ALPHABET_SIZE; ++i)
    {
        uint8_t sym = freq_table[i].symbol;
        model->alphabet[i] = sym;
        model->index[sym] = (uint8_t)i;
    }

    // search the best (k, q_escape) pair: with q_escape = Q, every rank with q = rank >> k >= Q is written
    // as Q unary bits + 1 zero bit + 1 raw byte (Q + 9 bits), the others use normal rice (q + 1 + k bits)
    uint8_t best_k = 2;
    uint8_t best_q_escape = q_escape_for_k[2];
    uint64_t min_total_bits = UINT64_MAX;

    uint64_t q_count[LE_ALPHABET_SIZE]; // rank counts bucketed by q = rank >> k
    uint64_t rem_bits_sum[LE_ALPHABET_SIZE];

    for (uint8_t candidate_k = 0; candidate_k < 8; ++candidate_k)
    {
        uint32_t max_q = 0;
        uint64_t suffix = 0; // count of the ranks with q >= current Q

        memset(q_count, 0, sizeof(q_count));
        for (uint32_t index = 0; index < LE_ALPHABET_SIZE; ++index)
        {
            uint32_t count = freq_table[index].count;
            if (count == 0) continue;

            uint32_t q = index >> candidate_k;
            q_count[q] += count;
            suffix += count;
            if (q > max_q)
                max_q = q;
        }

        // beyond the largest q that occurs the escape never fires, so Q = max_q + 1 costs the same as any
        // larger Q. the decoder refills its 64-bit reservoir only below 32 bits, so every read must stay
        // under 32 bits: Q + 1 for the escape flag, q + 1 + k for the rice value
        uint32_t max_q_escape = max_q + 1;
        if (max_q_escape > 31)
            max_q_escape = 31;
        if (max_q_escape > 32 - candidate_k)
            max_q_escape = 32 - candidate_k;

        uint64_t prefix = 0; // bits of the ranks with q < current Q, written with normal rice
        for (uint32_t q = 1; q <= max_q_escape; ++q)
        {
            suffix -= q_count[q - 1];
            prefix += q_count[q - 1] * (q + candidate_k); // a rank with q' = q - 1 costs q' + 1 + k = q + k bits

            uint64_t total_bits = suffix * (q + 9) + prefix;
            if (total_bits < min_total_bits)
            {
                min_total_bits = total_bits;
                best_k = candidate_k;
                best_q_escape = (uint8_t)q;
            }
        }
    }

    for (uint8_t candidate_k = 0; candidate_k <= LE_MAX_GO3_K; ++candidate_k)
    {
        uint32_t cut = 1u << candidate_k;
        uint32_t max_q = 0;
        uint64_t suffix = 0;

        memset(q_count, 0, sizeof(q_count));
        memset(rem_bits_sum, 0, sizeof(rem_bits_sum));
        for (uint32_t index = 0; index < LE_ALPHABET_SIZE; ++index)
        {
            uint32_t count = freq_table[index].count;
            if (count == 0) continue;

            uint32_t q = ((index >> candidate_k) * 171u) >> 9;
            uint32_t r = index - q * (3u << candidate_k);
            q_count[q] += count;
            rem_bits_sum[q] += (uint64_t)count * ((r < cut) ? (candidate_k + 1) : (candidate_k + 2));
            suffix += count;
            if (q > max_q)
                max_q = q;
        }

        uint32_t max_q_escape = max_q + 1;
        if (max_q_escape > 31)
            max_q_escape = 31;
        if (max_q_escape > 32u - (uint32_t)(candidate_k + 2))
            max_q_escape = 32u - (uint32_t)(candidate_k + 2);

        uint64_t prefix = 0;
        for (uint32_t q = 1; q <= max_q_escape; ++q)
        {
            suffix -= q_count[q - 1];
            prefix += q_count[q - 1] * q + rem_bits_sum[q - 1];

            uint64_t total_bits = suffix * (q + 9) + prefix;
            if (total_bits < min_total_bits)
            {
                min_total_bits = total_bits;
                best_k = (uint8_t)(LE_K_GOLOMB3 | candidate_k);
                best_q_escape = (uint8_t)q;
            }
        }
    }

    // compute the actual number of symbols as it could be lower if some symbols are not in stream
    uint32_t i=0;
    while (i<num_symbols && freq_table[i].count > 0)
        i++;
    
    model->num_symbols = (uint16_t)i;
    model->k = best_k;
    model->q_escape = best_q_escape;
    model->k_trend = 0;
    model->is_static = true;
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_static_model_load(le_model *model, const uint8_t* alphabet, uint32_t num_symbols, uint8_t k, uint8_t q_escape)
{
    *model = (le_model) {0};
    memcpy(model->alphabet, alphabet, num_symbols);
    model->is_static = true;

    uint8_t k_value = k & LE_K_PARAM_MASK;
    if (k & LE_K_GOLOMB3)
        model->k = (uint8_t)(LE_K_GOLOMB3 | ((k_value > LE_MAX_GO3_K) ? LE_MAX_GO3_K : k_value));
    else
        model->k = (k_value > LE_MAX_K) ? LE_MAX_K : k_value;

    model->q_escape = q_escape;
    model->num_symbols = (uint16_t)num_symbols;

    for (uint32_t i = 0; i < num_symbols; ++i)
        model->index[model->alphabet[i]] = (uint8_t)i;
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void rice_encode(le_stream *s, uint32_t value, uint8_t k, uint8_t q_escape) 
{
    uint32_t q = value >> k;
    uint32_t q_limit = q_escape;
    uint32_t r = value & ((1U << k) - 1U);

    // checks if raw value is cheaper
    q = (q >= q_limit) ? q_limit : q;

    // unary prefix: q ones followed by a zero
    le_write_bits(s, (1ULL << q) - 1ULL, (uint8_t)(q + 1));

    // remainder or rawbyte
    if (q == q_limit)
        le_write_byte(s, (uint8_t)value);
    else if (k > 0) 
        le_write_bits(s, (uint8_t)r, k);
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline uint8_t rice_decode(le_stream *s, uint8_t k, uint8_t q_escape) 
{
    if (s->bits_available < 32) 
        le_refill(s);

    uint32_t q = le_ctz64(~s->bit_reservoir | (1ULL << 63));
    uint32_t q_limit = q_escape;

    if (q >= q_limit)
    {
        // bound the shift: a crafted q_escape could reach 64
        if ((q_limit + 1) >= 64 || s->bits_available < (q_limit + 1))
        {
            s->status = LE_BUFFER_OVERRUN;
            return 0;
        }
        s->bit_reservoir >>= (q_limit + 1);
        s->bits_available -= (q_limit + 1);
        return le_read_byte(s);
    }

    uint32_t total_bits = q + 1 + k;
    // bound the shift: a crafted q / k pair could reach 64
    if ((total_bits >= 64) || (s->bits_available < total_bits))
    {
        s->status = LE_BUFFER_OVERRUN;
        return 0;
    }

    uint32_t val = (uint32_t)s->bit_reservoir;
    
    s->bit_reservoir >>= total_bits;
    s->bits_available -= total_bits;

    uint32_t r = (val >> (q + 1)) & ((1U << k) - 1);
    return (uint8_t)((q << k) | r);
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void golomb3_encode(le_stream* s, uint32_t value, uint8_t k, uint8_t q_escape)
{
    uint32_t q = (((value >> k) * 171u) >> 9);
    uint32_t r = value - q * (3u << k);
    uint32_t q_limit = q_escape;

    q = (q >= q_limit) ? q_limit : q;
    le_write_bits(s, (1ULL << q) - 1ULL, (uint8_t)(q + 1));

    if (q == q_limit)
        le_write_byte(s, value);
    else
    {
        uint32_t cut = 1u << k;
        if (r < cut)
            le_write_bits(s, r, (uint8_t)(k + 1));
        else
        {
            uint32_t li = r - cut;
            uint32_t code = cut + (li >> 1);
            code |= (li & 1u) << (k + 1);
            le_write_bits(s, code, (uint8_t)(k + 2));
        }
    }
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline uint8_t golomb3_decode(le_stream* s, uint8_t k, uint8_t q_escape)
{
    if (s->bits_available < 32)
        le_refill(s);

    uint32_t q = le_ctz64(~s->bit_reservoir | (1ULL << 63));
    uint32_t q_limit = q_escape;

    if (q >= q_limit)
    {
        if ((q_limit + 1) >= 64 || s->bits_available < (q_limit + 1))
        {
            s->status = LE_BUFFER_OVERRUN;
            return 0;
        }
        s->bit_reservoir >>= (q_limit + 1);
        s->bits_available -= (q_limit + 1);
        return le_read_byte(s);
    }

    uint32_t cut = 1u << k;
    uint32_t short_bits = k + 1;
    uint32_t prefix_bits = q + 1;
    if (prefix_bits >= 64)
    {
        s->status = LE_BUFFER_OVERRUN;
        return 0;
    }

    uint64_t shifted = s->bit_reservoir >> prefix_bits;
    uint32_t v = (uint32_t)(shifted & ((1u << short_bits) - 1u));
    uint32_t long_code = (v >= cut) ? 1u : 0u;
    uint32_t total_bits = prefix_bits + short_bits + long_code;
    if ((total_bits >= 64) || (s->bits_available < total_bits))
    {
        s->status = LE_BUFFER_OVERRUN;
        return 0;
    }

    s->bit_reservoir >>= total_bits;
    s->bits_available -= total_bits;

    uint32_t extra = (uint32_t)(shifted >> short_bits) & 1u;
    uint32_t r = v + ((v - cut + extra) & (0u - long_code));
    return (uint8_t)(q * (3u << k) + r);
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_model_update_k(le_model* model, uint8_t value)
{
    if (value < (1U << model->k) && model->k > 0) 
        model->k_trend--;
    else if (value > (3U << model->k) && model->k < 7) 
        model->k_trend++;

    // soft adaptation
    if (model->k_trend > LE_K_TREND_THRESHOLD)
    {
        model->k++;
        model->k_trend = 0;
    }
    else if (model->k_trend < -LE_K_TREND_THRESHOLD)
    {
        model->k--;
        model->k_trend = 0;
    }
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_model_promote(le_model* model, uint32_t index)
{
    if (index == 0 || model->k >= 6)
        return;

    uint32_t target = index / 2;
    uint8_t value = model->alphabet[index];

    for (uint32_t i = index; i > target; --i)
    {
        uint8_t v = model->alphabet[i - 1];
        model->alphabet[i] = v;
        model->index[v] = (uint8_t)i;
    }

    model->alphabet[target] = value;
    model->index[value] = (uint8_t)target;
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_encode_symbol(le_stream *s, le_model *model, uint8_t value)
{
    uint32_t index = model->index[value];

    
    if (model->is_static)
    {
        if (model->k & LE_K_GOLOMB3)
            golomb3_encode(s, index, model->k & LE_K_PARAM_MASK, model->q_escape);
        else
            rice_encode(s, index, model->k & LE_K_PARAM_MASK, model->q_escape);
    }
    else
    {
        rice_encode(s, index, model->k, q_escape_for_k[model->k]);
        le_model_promote(model, index);
        le_model_update_k(model, (uint8_t)index);
    }
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline uint8_t le_decode_symbol(le_stream *restrict s, le_model *restrict model) 
{
    uint8_t index;

    if (model->is_static)
    {
        if ((model->k & LE_K_GOLOMB3) == 0)
            index = rice_decode(s, model->k & LE_K_PARAM_MASK, model->q_escape);
        else
            index = golomb3_decode(s, model->k & LE_K_PARAM_MASK, model->q_escape);
    }
    else
    {
        index = rice_decode(s, model->k, q_escape_for_k[model->k]);
    }

    // the symbol must be read before the promotion, which shifts the alphabet entries
    uint8_t value = model->alphabet[index];

    if (!model->is_static)
    {
        le_model_promote(model, index);
        le_model_update_k(model, (uint8_t)index);
    }

    return value;
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline uint8_t zigzag8_encode(int8_t v)
{
    return (uint8_t)(((uint8_t)v << 1) ^ (v >> 7));
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline int8_t zigzag8_decode(uint8_t v)
{
    return (int8_t)((v >> 1) ^ -(int8_t)(v & 1));
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_encode_literal(le_stream *s, le_model* model, uint8_t value)
{
    rice_encode(s, value, model->k, q_escape_for_k[model->k]);
    le_model_update_k(model, value);
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline uint8_t le_decode_literal(le_stream* s, le_model* model)
{
    uint8_t value = rice_decode(s, model->k, q_escape_for_k[model->k]);
    le_model_update_k(model, value);
    return value;
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline void le_encode_delta(le_stream *s, le_model* model, int8_t delta)
{
    uint8_t zz = zigzag8_encode(delta);
    rice_encode(s, zz, model->k, q_escape_for_k[model->k]);
    le_model_update_k(model, zz);
}

// ----------------------------------------------------------------------------------------------------------------------------
static inline int8_t le_decode_delta(le_stream* s, le_model* model)
{
    uint8_t zz = rice_decode(s, model->k, q_escape_for_k[model->k]);
    le_model_update_k(model, zz);
    return zigzag8_decode(zz);
}

#endif
