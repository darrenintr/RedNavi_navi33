// Support texture2d_ms<T, access::read> for runtime-compiled MSL shaders
// (newLibraryWithSource:) without modifying the external AIR->SPIR-V translator.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline int rn_msl_is_ident(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static inline char *rn_msl_rewrite_texture2d_ms(const char *src, size_t len, uint32_t *outMask) {
    if (outMask) *outMask = 0;
    if (!src || len < 12) return NULL;
    static const char needle[] = "texture2d_ms";
    const size_t nlen = sizeof(needle) - 1;
    uint32_t mask = 0;
    int found = 0;
    for (size_t i = 0; i + nlen <= len; i++) {
        if (memcmp(src + i, needle, nlen) != 0) continue;
        if (i > 0 && rn_msl_is_ident(src[i - 1])) continue;
        if (i + nlen < len && rn_msl_is_ident(src[i + nlen])) continue;
        size_t j = i + nlen;
        while (j < len && (src[j] == ' ' || src[j] == '\t' || src[j] == '\r' || src[j] == '\n')) j++;
        if (j >= len || src[j] != '<') continue;
        found = 1;
        int depth = 0;
        while (j < len) {
            if (src[j] == '<') depth++;
            else if (src[j] == '>') { if (--depth == 0) { j++; break; } }
            j++;
        }
        while (j < len && src[j] != ',' && src[j] != ')' && src[j] != ';' && src[j] != '{') {
            if (j + 10 <= len && memcmp(src + j, "[[texture(", 10) == 0) {
                size_t k = j + 10;
                unsigned idx = 0, digits = 0;
                while (k < len && src[k] >= '0' && src[k] <= '9') {
                    idx = idx * 10u + (unsigned)(src[k] - '0');
                    digits++;
                    k++;
                }
                if (digits && idx < 32) mask |= 1u << idx;
                j = k;
                continue;
            }
            j++;
        }
    }
    if (!found) return NULL;
    char *dst = (char *)malloc(len + 1);
    if (!dst) return NULL;
    size_t out = 0;
    for (size_t i = 0; i < len; ) {
        if (i + nlen <= len && memcmp(src + i, needle, nlen) == 0 &&
            (i == 0 || !rn_msl_is_ident(src[i - 1])) &&
            (i + nlen == len || !rn_msl_is_ident(src[i + nlen]))) {
            size_t j = i + nlen;
            while (j < len && (src[j] == ' ' || src[j] == '\t' || src[j] == '\r' || src[j] == '\n')) j++;
            if (j < len && src[j] == '<') {
                memcpy(dst + out, "texture2d", 9);
                out += 9;
                i += nlen;
                continue;
            }
        }
        dst[out++] = src[i++];
    }
    dst[out] = '\0';
    if (outMask) *outMask = mask;
    return dst;
}

static inline int rn_spv_push(uint32_t **buf, size_t *len, size_t *cap, const uint32_t *words, size_t n) {
    if (*len + n > *cap) {
        size_t next = *cap ? *cap * 2 : 256;
        while (next < *len + n) next *= 2;
        uint32_t *grown = (uint32_t *)realloc(*buf, next * sizeof(uint32_t));
        if (!grown) return 0;
        *buf = grown;
        *cap = next;
    }
    memcpy(*buf + *len, words, n * sizeof(uint32_t));
    *len += n;
    return 1;
}

static inline unsigned rn_spv_img_operand_words(uint32_t bit) {
    switch (bit) {
    case 0x01u: return 1;
    case 0x02u: return 1;
    case 0x04u: return 2;
    case 0x08u: return 1;
    case 0x10u: return 1;
    case 0x20u: return 1;
    case 0x40u: return 1;
    case 0x80u: return 1;
    case 0x100u: return 1;
    case 0x200u: return 1;
    case 0x8000u: return 1;
    default: return 0;
    }
}

static inline int rn_spirv_patch_ms_textures(const uint32_t *in, size_t inBytes, uint32_t stageSet,
                                             const uint32_t *msBindings, unsigned nMsBindings,
                                             uint32_t **outSpv, size_t *outBytes) {
    if (!in || inBytes < 20 || (inBytes & 3) || !outSpv || !outBytes) return 0;
    const size_t nwords = inBytes / 4;
    if (in[0] != 0x07230203u) return 0;
    const uint32_t origBound = in[3];
    if (!origBound || origBound > (1u << 20)) return 0;
    if (!nMsBindings) {
        uint32_t *copy = (uint32_t *)malloc(inBytes);
        if (!copy) return 0;
        memcpy(copy, in, inBytes);
        *outSpv = copy;
        *outBytes = inBytes;
        return 1;
    }

    uint32_t *descSet = (uint32_t *)malloc(origBound * sizeof(uint32_t));
    uint32_t *binding = (uint32_t *)malloc(origBound * sizeof(uint32_t));
    uint8_t *hasSet = (uint8_t *)calloc(origBound, 1);
    uint8_t *hasBind = (uint8_t *)calloc(origBound, 1);
    uint32_t *ptrPointee = (uint32_t *)calloc(origBound, sizeof(uint32_t));
    uint32_t *ptrClass = (uint32_t *)calloc(origBound, sizeof(uint32_t));
    uint8_t *isImgType = (uint8_t *)calloc(origBound, 1);
    uint32_t *varPtrType = (uint32_t *)calloc(origBound, sizeof(uint32_t));
    uint8_t *isUniformVar = (uint8_t *)calloc(origBound, 1);
    uint8_t *isMsVar = (uint8_t *)calloc(origBound, 1);
    uint8_t *imgTypeUsedByMs = (uint8_t *)calloc(origBound, 1);
    uint8_t *imgTypeUsedByNonMs = (uint8_t *)calloc(origBound, 1);
    uint32_t *cloneImgType = (uint32_t *)calloc(origBound, sizeof(uint32_t));
    uint32_t *clonePtrType = (uint32_t *)calloc(origBound, sizeof(uint32_t));
    uint8_t *isMsVal = (uint8_t *)calloc(origBound, 1);
    uint32_t *msValNewType = (uint32_t *)calloc(origBound, sizeof(uint32_t));
    int ok = descSet && binding && hasSet && hasBind && ptrPointee && ptrClass && isImgType &&
        varPtrType && isUniformVar && isMsVar && imgTypeUsedByMs && imgTypeUsedByNonMs &&
        cloneImgType && clonePtrType && isMsVal && msValNewType;
    if (!ok) goto cleanup;

    uint32_t u32TypeId = 0, u32ZeroId = 0;
    size_t pos = 5;
    while (pos < nwords) {
        const uint32_t w0 = in[pos], wc = w0 >> 16, op = w0 & 0xffffu;
        if (!wc || pos + wc > nwords) { ok = 0; goto cleanup; }
        if (op == 71u && wc >= 4 && in[pos + 1] < origBound) {
            if (in[pos + 2] == 34u) { descSet[in[pos + 1]] = in[pos + 3]; hasSet[in[pos + 1]] = 1; }
            else if (in[pos + 2] == 33u) { binding[in[pos + 1]] = in[pos + 3]; hasBind[in[pos + 1]] = 1; }
        } else if (op == 21u && wc == 4 && in[pos + 2] == 32u && in[pos + 3] == 0u && in[pos + 1] < origBound) {
            u32TypeId = in[pos + 1];
        } else if (op == 43u && wc == 4 && in[pos + 1] == u32TypeId && in[pos + 3] == 0u && in[pos + 2] < origBound) {
            u32ZeroId = in[pos + 2];
        } else if (op == 25u && wc >= 9 && in[pos + 1] < origBound) {
            isImgType[in[pos + 1]] = 1;
        } else if (op == 32u && wc == 4 && in[pos + 1] < origBound) {
            ptrClass[in[pos + 1]] = in[pos + 2];
            ptrPointee[in[pos + 1]] = in[pos + 3];
        } else if (op == 59u && wc >= 4 && in[pos + 2] < origBound) {
            if (in[pos + 3] == 0u) {
                isUniformVar[in[pos + 2]] = 1;
                varPtrType[in[pos + 2]] = in[pos + 1];
            }
        }
        pos += wc;
    }

    int anyMs = 0;
    for (uint32_t id = 0; id < origBound; id++) {
        if (!isUniformVar[id]) continue;
        const uint32_t pt = varPtrType[id];
        if (pt >= origBound) continue;
        const uint32_t it = ptrPointee[pt];
        if (it >= origBound || !isImgType[it]) continue;
        int match = 0;
        if (hasSet[id] && hasBind[id] && descSet[id] == stageSet) {
            for (unsigned k = 0; k < nMsBindings; k++)
                if (binding[id] == msBindings[k]) { match = 1; break; }
        }
        if (match) {
            isMsVar[id] = 1;
            imgTypeUsedByMs[it] = 1;
            anyMs = 1;
        } else {
            imgTypeUsedByNonMs[it] = 1;
        }
    }

    uint32_t nextBound = origBound;
    for (uint32_t it = 0; it < origBound; it++) {
        if (imgTypeUsedByMs[it] && imgTypeUsedByNonMs[it]) cloneImgType[it] = nextBound++;
    }
    for (uint32_t pt = 0; pt < origBound; pt++) {
        const uint32_t it = ptrPointee[pt];
        if (ptrClass[pt] == 0u && it < origBound && cloneImgType[it]) clonePtrType[pt] = nextBound++;
    }

    pos = 5;
    int needZeroConst = 0;
    while (pos < nwords) {
        const uint32_t w0 = in[pos], wc = w0 >> 16, op = w0 & 0xffffu;
        if (op == 61u && wc >= 4 && in[pos + 2] < origBound && in[pos + 3] < origBound) {
            if (isMsVar[in[pos + 3]]) {
                isMsVal[in[pos + 2]] = 1;
                const uint32_t rt = in[pos + 1];
                if (rt < origBound && cloneImgType[rt]) msValNewType[in[pos + 2]] = cloneImgType[rt];
            }
        } else if (op == 83u && wc == 4 && in[pos + 2] < origBound && in[pos + 3] < origBound) {
            if (isMsVal[in[pos + 3]]) {
                isMsVal[in[pos + 2]] = 1;
                msValNewType[in[pos + 2]] = msValNewType[in[pos + 3]];
            }
        } else if (op == 95u && wc == 5 && in[pos + 3] < origBound && isMsVal[in[pos + 3]]) {
            needZeroConst = 1;
        }
        pos += wc;
    }

    uint32_t synthU32Type = 0, synthZero = 0;
    if (needZeroConst && !u32ZeroId) {
        if (!u32TypeId) { synthU32Type = nextBound++; u32TypeId = synthU32Type; }
        synthZero = nextBound++;
        u32ZeroId = synthZero;
    }

    uint32_t *out = NULL;
    size_t outLen = 0, outCap = 0;
    uint32_t hdr[5] = {in[0], in[1], in[2], nextBound, in[4]};
    if (!rn_spv_push(&out, &outLen, &outCap, hdr, 5)) { ok = 0; goto cleanup; }

    int emittedSynth = 0;
    pos = 5;
    while (pos < nwords) {
        const uint32_t w0 = in[pos], wc = w0 >> 16, op = w0 & 0xffffu;
        if (!anyMs) {
            if (!rn_spv_push(&out, &outLen, &outCap, in + pos, wc)) { free(out); ok = 0; goto cleanup; }
            pos += wc;
            continue;
        }
        if (synthZero && !emittedSynth && op == 54u) {
            if (synthU32Type) {
                uint32_t ti[4] = {(4u << 16) | 21u, synthU32Type, 32u, 0u};
                if (!rn_spv_push(&out, &outLen, &outCap, ti, 4)) { free(out); ok = 0; goto cleanup; }
            }
            uint32_t ci[4] = {(4u << 16) | 43u, u32TypeId, synthZero, 0u};
            if (!rn_spv_push(&out, &outLen, &outCap, ci, 4)) { free(out); ok = 0; goto cleanup; }
            emittedSynth = 1;
        }
        if (op == 25u && wc >= 9 && in[pos + 1] < origBound && imgTypeUsedByMs[in[pos + 1]]) {
            const uint32_t it = in[pos + 1];
            if (cloneImgType[it]) {
                if (!rn_spv_push(&out, &outLen, &outCap, in + pos, wc)) { free(out); ok = 0; goto cleanup; }
                uint32_t cloned[16];
                if (wc > 16) { free(out); ok = 0; goto cleanup; }
                memcpy(cloned, in + pos, wc * sizeof(uint32_t));
                cloned[1] = cloneImgType[it];
                cloned[6] = 1u;
                if (!rn_spv_push(&out, &outLen, &outCap, cloned, wc)) { free(out); ok = 0; goto cleanup; }
            } else {
                uint32_t patched[16];
                if (wc > 16) { free(out); ok = 0; goto cleanup; }
                memcpy(patched, in + pos, wc * sizeof(uint32_t));
                patched[6] = 1u;
                if (!rn_spv_push(&out, &outLen, &outCap, patched, wc)) { free(out); ok = 0; goto cleanup; }
            }
            pos += wc;
            continue;
        }
        if (op == 32u && wc == 4 && in[pos + 1] < origBound && clonePtrType[in[pos + 1]]) {
            const uint32_t pt = in[pos + 1];
            if (!rn_spv_push(&out, &outLen, &outCap, in + pos, wc)) { free(out); ok = 0; goto cleanup; }
            uint32_t cloned[4] = {in[pos], clonePtrType[pt], in[pos + 2], cloneImgType[ptrPointee[pt]]};
            if (!rn_spv_push(&out, &outLen, &outCap, cloned, 4)) { free(out); ok = 0; goto cleanup; }
            pos += wc;
            continue;
        }
        if (op == 59u && wc >= 4 && in[pos + 2] < origBound && isMsVar[in[pos + 2]] &&
            in[pos + 1] < origBound && clonePtrType[in[pos + 1]]) {
            uint32_t patched[8];
            if (wc > 8) { free(out); ok = 0; goto cleanup; }
            memcpy(patched, in + pos, wc * sizeof(uint32_t));
            patched[1] = clonePtrType[in[pos + 1]];
            if (!rn_spv_push(&out, &outLen, &outCap, patched, wc)) { free(out); ok = 0; goto cleanup; }
            pos += wc;
            continue;
        }
        if ((op == 61u || op == 83u) && wc >= 4 && in[pos + 2] < origBound && msValNewType[in[pos + 2]]) {
            uint32_t patched[8];
            if (wc > 8) { free(out); ok = 0; goto cleanup; }
            memcpy(patched, in + pos, wc * sizeof(uint32_t));
            patched[1] = msValNewType[in[pos + 2]];
            if (!rn_spv_push(&out, &outLen, &outCap, patched, wc)) { free(out); ok = 0; goto cleanup; }
            pos += wc;
            continue;
        }
        if (op == 103u && wc == 5 && in[pos + 3] < origBound && isMsVal[in[pos + 3]]) {
            uint32_t q[4] = {(4u << 16) | 104u, in[pos + 1], in[pos + 2], in[pos + 3]};
            if (!rn_spv_push(&out, &outLen, &outCap, q, 4)) { free(out); ok = 0; goto cleanup; }
            pos += wc;
            continue;
        }
        if (op == 95u && wc >= 5 && in[pos + 3] < origBound && isMsVal[in[pos + 3]]) {
            uint32_t f[24];
            if (wc + 2 > 24) { free(out); ok = 0; goto cleanup; }
            if (wc == 5) {
                f[0] = (7u << 16) | 95u;
                f[1] = in[pos + 1]; f[2] = in[pos + 2]; f[3] = in[pos + 3]; f[4] = in[pos + 4];
                f[5] = 0x40u;
                f[6] = u32ZeroId;
                if (!rn_spv_push(&out, &outLen, &outCap, f, 7)) { free(out); ok = 0; goto cleanup; }
            } else {
                const uint32_t oldMask = in[pos + 5];
                const uint32_t newMask = (oldMask & ~0x02u) | 0x40u;
                uint32_t sampleId = u32ZeroId;
                size_t inIdx = pos + 6, outIdx = 6;
                f[1] = in[pos + 1]; f[2] = in[pos + 2]; f[3] = in[pos + 3]; f[4] = in[pos + 4];
                f[5] = newMask;
                int insertedSample = 0;
                for (uint32_t bit = 1u; bit <= 0x8000u; bit <<= 1) {
                    const unsigned nw = rn_spv_img_operand_words(bit);
                    if (bit == 0x02u && (oldMask & bit)) {
                        if (inIdx < pos + wc) sampleId = in[inIdx];
                        inIdx += nw;
                        continue;
                    }
                    if (bit == 0x40u) {
                        if (oldMask & bit) {
                            if (inIdx < pos + wc) sampleId = in[inIdx];
                            inIdx += nw;
                        }
                        f[outIdx++] = sampleId;
                        insertedSample = 1;
                        continue;
                    }
                    if (oldMask & bit) {
                        for (unsigned k = 0; k < nw && inIdx < pos + wc; k++) f[outIdx++] = in[inIdx++];
                    }
                }
                while (inIdx < pos + wc) f[outIdx++] = in[inIdx++];
                if (!insertedSample) f[outIdx++] = sampleId;
                f[0] = ((uint32_t)outIdx << 16) | 95u;
                if (!rn_spv_push(&out, &outLen, &outCap, f, outIdx)) { free(out); ok = 0; goto cleanup; }
            }
            pos += wc;
            continue;
        }
        if (!rn_spv_push(&out, &outLen, &outCap, in + pos, wc)) { free(out); ok = 0; goto cleanup; }
        pos += wc;
    }

    *outSpv = out;
    *outBytes = outLen * sizeof(uint32_t);
cleanup:
    free(descSet); free(binding); free(hasSet); free(hasBind);
    free(ptrPointee); free(ptrClass); free(isImgType); free(varPtrType);
    free(isUniformVar); free(isMsVar); free(imgTypeUsedByMs); free(imgTypeUsedByNonMs);
    free(cloneImgType); free(clonePtrType); free(isMsVal); free(msValNewType);
    return ok;
}
