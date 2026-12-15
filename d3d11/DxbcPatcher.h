<<<<<<< HEAD
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
#include <algorithm>

namespace DxbcPatcher {

    struct PatchInfo {
        uint32_t oldTemps = 0;
        uint32_t newTemps = 0;
        uint32_t captureCount = 0;
        uint32_t loopCount = 0;
        bool hasOut = false;
        bool hasUav = false;
        bool hasDepthOut = false;
        bool hasDiscard = false;
        bool hasExtOut = false;
    };

    namespace detail {
        inline uint32_t RotL(uint32_t x, uint32_t n) { return (x << n) | (x >> (32 - n)); }

        inline void Md5Transform(uint32_t state[4], const uint8_t block[64]) {
            uint32_t x[16];
            memcpy(x, block, 64);
            uint32_t a = state[0], b = state[1], c = state[2], d = state[3];

            static const uint32_t k[64] = {
                0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
                0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
                0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
                0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
                0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
                0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
                0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
                0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
            };
            static const uint32_t s[64] = {
                7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
                5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
                4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
                6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
            };
            for (int i = 0; i < 64; ++i) {
                uint32_t f, g;
                if (i < 16) { f = (b & c) | ((~b) & d); g = i; }
                else if (i < 32) { f = (d & b) | ((~d) & c); g = (5 * i + 1) & 15; }
                else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
                else { f = c ^ (b | (~d)); g = (7 * i) & 15; }
                uint32_t temp = d;
                d = c;
                c = b;
                b = b + RotL(a + f + k[i] + x[g], s[i]);
                a = temp;
            }
            state[0] += a; state[1] += b; state[2] += c; state[3] += d;
        }

        inline bool IsDeclOpcode(uint32_t op, bool inDeclSection) {
            if (inDeclSection && op == 53u) return true;
            if (op >= 88u && op <= 106u) return true;
            if (op >= 143u && op <= 162u) return true;
            if (op == 211u) return true;
            return false;
        }

        inline bool IsSafeSingleDestOp(uint32_t op) {
            switch (op) {
            case 0u: case 1u: case 11u: case 12u: case 14u: case 15u: case 16u: case 17u:
            case 24u: case 25u: case 26u: case 27u: case 28u: case 29u: case 30u:
            case 33u: case 34u: case 35u: case 36u: case 37u: case 39u: case 40u:
            case 41u: case 42u: case 43u: case 45u: case 46u: case 47u: case 49u:
            case 50u: case 51u: case 52u: case 54u: case 55u: case 56u: case 57u:
            case 59u: case 60u: case 61u: case 64u: case 65u: case 66u: case 67u:
            case 68u: case 69u: case 70u: case 71u: case 72u: case 73u: case 74u:
            case 75u: case 79u: case 80u: case 82u: case 83u: case 84u: case 85u:
            case 86u: case 87u:
                return true;
            default:
                return false;
            }
        }

        inline uint32_t MakeTempWrite(uint32_t reg, uint32_t mask = 0xFu) {
            (void)reg;
            return 2u | (0u << 2) | ((mask & 0xFu) << 4) | (0u << 12) | (1u << 20);
        }
        inline uint32_t MakeTempSwz(uint32_t reg, uint32_t swz = 0xE4u) {
            (void)reg;
            return 2u | (1u << 2) | ((swz & 0xFFu) << 4) | (0u << 12) | (1u << 20);
        }
        inline uint32_t MakeTempSel1(uint32_t comp) {
            return 2u | (2u << 2) | ((comp & 3u) << 4) | (0u << 12) | (1u << 20);
        }
        inline uint32_t MakeImm4Tok() { return 2u | (4u << 12); }
        inline uint32_t MakeImm1Tok() { return 1u | (4u << 12); }
    }

    inline bool ComputeDxbcChecksum(const uint8_t* data, size_t size, uint32_t outHash[4]) {
        if (!data || size < 32) return false;
        uint32_t state[4] = { 0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u };

        const uint8_t* body = data + 20;
        uint32_t bodySize = (uint32_t)(size - 20);
        uint32_t dwBits = bodySize * 8u;

        uint32_t fullBytes = bodySize & ~63u;
        for (uint32_t off = 0; off < fullBytes; off += 64) {
            detail::Md5Transform(state, body + off);
        }

        uint32_t lastLen = bodySize - fullBytes;
        const uint8_t* lastPtr = body + fullBytes;
        uint8_t blk[64];

        if (lastLen >= 56) {
            memset(blk, 0, 64);
            memcpy(blk, lastPtr, lastLen);
            blk[lastLen] = 0x80;
            detail::Md5Transform(state, blk);

            memset(blk, 0, 64);
            memcpy(blk, &dwBits, 4);
            uint32_t w15 = (dwBits >> 2) | 1u;
            memcpy(blk + 60, &w15, 4);
            detail::Md5Transform(state, blk);
        }
        else {
            memset(blk, 0, 64);
            memcpy(blk, &dwBits, 4);
            if (lastLen > 0) memcpy(blk + 4, lastPtr, lastLen);
            blk[4 + lastLen] = 0x80;
            uint32_t w15 = (dwBits >> 2) | 1u;
            memcpy(blk + 60, &w15, 4);
            detail::Md5Transform(state, blk);
        }

        memcpy(outHash, state, 16);
        return true;
    }

    inline bool VerifyDxbcChecksum(const void* data, size_t size) {
        uint32_t h[4] = {};
        if (!ComputeDxbcChecksum((const uint8_t*)data, size, h)) return false;
        return memcmp(h, (const uint8_t*)data + 4, 16) == 0;
    }

    inline bool PatchDxbcForOccupancy(const void* srcBytes, size_t srcSize,
        std::vector<uint8_t>& outBytes, uint32_t targetTemps = 62,
        const char** errMsg = nullptr, bool forcePsStyle = false,
        uint32_t minExtraTemps = 0, uint32_t maxTotalTemps = 128,
        PatchInfo* outInfo = nullptr) {

        auto Fail = [&](const char* msg) {
            if (errMsg) *errMsg = msg;
            return false;
            };

        if (!srcBytes || srcSize < 36) return Fail("Gecersiz DXBC boyutu");
        const uint8_t* src = (const uint8_t*)srcBytes;
        if (memcmp(src, "DXBC", 4) != 0) return Fail("DXBC imzasi yok");
        if (!VerifyDxbcChecksum(src, srcSize)) return Fail("Orijinal DXBC checksum dogrulanamadi");

        uint32_t chunkCount = 0;
        memcpy(&chunkCount, src + 28, 4);
        if (chunkCount == 0 || 32 + chunkCount * 4 > srcSize) return Fail("Bozuk chunk tablosu");

        std::vector<uint32_t> chunkOffsets(chunkCount);
        memcpy(chunkOffsets.data(), src + 32, chunkCount * 4);

        int shexIdx = -1;
        for (uint32_t i = 0; i < chunkCount; ++i) {
            uint32_t off = chunkOffsets[i];
            if (off + 8 > srcSize) return Fail("Chunk offset tasmasi");
            if (memcmp(src + off, "SHEX", 4) == 0 || memcmp(src + off, "SHDR", 4) == 0) {
                shexIdx = (int)i;
                break;
            }
        }
        if (shexIdx < 0) return Fail("SHEX/SHDR chunk bulunamadi");

        uint32_t shexOff = chunkOffsets[shexIdx];
        uint32_t shexByteSize = 0;
        memcpy(&shexByteSize, src + shexOff + 4, 4);
        if (shexOff + 8 + shexByteSize > srcSize || (shexByteSize % 4) != 0 || shexByteSize < 8)
            return Fail("Bozuk SHEX boyutu");

        std::vector<uint32_t> toks(shexByteSize / 4);
        memcpy(toks.data(), src + shexOff + 8, shexByteSize);

        // D3D10_SB_PIXEL_SHADER = 0, D3D10_SB_VERTEX_SHADER = 1, D3D11_SB_COMPUTE_SHADER = 5
        uint32_t progType = (toks[0] >> 16) & 0xFFFFu;
        uint32_t majorVer = (toks[0] >> 4) & 0xFu;
        uint32_t minorVer = toks[0] & 0xFu;
        if (majorVer < 4u || majorVer > 5u || (majorVer == 5u && minorVer > 0u))
            return Fail("Desteklenmeyen shader modeli (SM 4.x/5.0 disi)");
        if (progType != 0u && progType != 1u && progType != 5u)
            return Fail("Atlanan shader tipi (GS/HS/DS)");

        bool useUavMode = (progType == 5u && !forcePsStyle);

        int dclTempsPos = -1;
        uint32_t oldTemps = 0;
        size_t firstExecIdx = 0;
        bool inDecl = true;

        bool hasSeed = false;
        int seedPrio = 0;
        uint32_t seedType = 0, seedReg = 0, seedComp = 0;
        bool seedHasIndex = false;

        bool hasOut = false;
        uint32_t outReg = 0, outMask = 0xFu;

        bool hasDepthOut = false;
        uint32_t depthOutTok = 0;
        bool hasExtOut = false;
        bool hasDiscard = false;

        bool hasUav = false;
        int uavPrio = 0;
        uint32_t uavSlot = 0, uavKind = 0;

        std::vector<size_t> retPositions;
        bool hasRetc = false;

        struct CaptureSite { size_t insertPos; uint32_t srcReg; uint32_t srcComp; };
        std::vector<CaptureSite> captureSites;

        struct LoopEndSite { size_t insertPos; uint32_t srcReg; uint32_t srcComp; bool hasSrc; };
        std::vector<LoopEndSite> loopEndSites;
        uint32_t loopDepth = 0;
        uint32_t loopBranchDepth = 0;
        bool hasLoopSrc = false;
        uint32_t loopSrcReg = 0, loopSrcComp = 0;

        size_t i = 2;
        while (i < toks.size()) {
            uint32_t t = toks[i];
            uint32_t op = t & 0x7FFu;
            uint32_t len = (op == 53u) ? ((i + 1 < toks.size()) ? toks[i + 1] : 0u) : ((t >> 24) & 0x7Fu);
            if (len == 0 || i + len > toks.size()) return Fail("Bozuk instruction uzunlugu");

            if (inDecl) {
                if (detail::IsDeclOpcode(op, true)) {
                    if (op == 104u && len >= 2) {
                        dclTempsPos = (int)i;
                        oldTemps = toks[i + 1];
                    }
                    else if ((op == 95u || op == 96u || op == 97u || op == 98u || op == 99u || op == 100u) && len >= 2) {
                        uint32_t opTok = toks[i + 1];
                        uint32_t opType = (opTok >> 12) & 0xFFu;
                        uint32_t dim = (opTok >> 20) & 0x3u;
                        uint32_t mask = (opTok >> 4) & 0xFu;
                        uint32_t comp = 0;
                        for (uint32_t c = 0; c < 4; ++c) { if (mask & (1u << c)) { comp = c; break; } }

                        if ((opTok >> 31) == 0u && ((opTok & 3u) == 2u || (opTok & 3u) == 1u)) {
                            if ((opType == 32u || opType == 34u || opType == 36u) && dim == 0u && seedPrio < 4) {
                                hasSeed = true; seedPrio = 4; seedType = opType; seedHasIndex = false; seedReg = 0;
                                seedComp = ((opTok & 3u) == 1u) ? 0u : comp;
                            }
                            else if ((opTok & 3u) == 2u && opType == 1u && dim == 1u && len >= 3 && mask != 0u) {
                                int prio = 1;
                                if (op == 100u) {
                                    prio = (len >= 4 && toks[i + len - 1] == 1u) ? 4 : 2; // SV_Position > diger PS SIV
                                }
                                else if (op == 98u && (((t >> 11) & 0xFu) != 1u)) {
                                    prio = 3; // constant olmayan PS input
                                }
                                if (prio > seedPrio) {
                                    hasSeed = true; seedPrio = prio; seedType = 1u; seedHasIndex = true; seedReg = toks[i + 2]; seedComp = comp;
                                }
                            }
                        }
                    }
                    else if ((op == 101u || op == 103u) && len >= 2) {
                        uint32_t opTok = toks[i + 1];
                        uint32_t opType = (opTok >> 12) & 0xFFu;
                        uint32_t dim = (opTok >> 20) & 0x3u;
                        uint32_t mask = (opTok >> 4) & 0xFu;
                        if ((opTok >> 31) == 0u && (opTok & 3u) == 2u && opType == 2u && dim == 1u && len >= 3 && mask != 0u) {
                            uint32_t r = toks[i + 2];
                            if (!hasOut || r == 0u) { hasOut = true; outReg = r; outMask = mask; }
                        }
                        else if (op == 101u && len == 2 && (opTok >> 31) == 0u &&
                            ((opTok & 3u) == 1u || (opTok & 3u) == 2u) && dim == 0u &&
                            (opType == 12u || opType == 38u || opType == 39u)) {
                            hasDepthOut = true;
                            depthOutTok = opTok;
                        }
                        else if ((opTok >> 31) == 1u && opType == 2u) {
                            hasExtOut = true;
                        }
                    }
                    else if ((op == 156u || op == 157u || op == 158u) && len >= 3) {
                        uint32_t opTok = toks[i + 1];
                        uint32_t opType = (opTok >> 12) & 0xFFu;
                        uint32_t dim = (opTok >> 20) & 0x3u;
                        if ((opTok >> 31) == 0u && opType == 30u && dim == 1u) {
                            int prio = (op == 157u) ? 4
                                : (op == 158u && len >= 4 && toks[i + 3] >= 16u) ? 3
                                : (op == 158u) ? 2 : 1;
                            if (!hasUav || prio > uavPrio) {
                                hasUav = true; uavPrio = prio; uavSlot = toks[i + 2]; uavKind = op;
                            }
                        }
                    }
                }
                else {
                    inDecl = false;
                    firstExecIdx = i;
                }
            }

            if (!inDecl) {
                if (op == 44u) break; // LABEL: subrutinlere (call/ret) dokunma
                if (op == 13u) hasDiscard = true;

                if (op == 48u) {
                    if (loopDepth == 0u) { hasLoopSrc = false; loopBranchDepth = 0u; }
                    ++loopDepth;
                }
                else if (op == 22u && loopDepth > 0u) {
                    if (loopDepth == 1u) {
                        loopEndSites.push_back({ i, loopSrcReg, loopSrcComp, hasLoopSrc });
                    }
                    --loopDepth;
                }
                else if (loopDepth == 1u) {
                    if (op == 31u || op == 76u) ++loopBranchDepth; // IF / SWITCH
                    else if ((op == 21u || op == 23u) && loopBranchDepth > 0u) --loopBranchDepth; // ENDIF / ENDSWITCH
                }

                if (op == 62u) retPositions.push_back(i);
                if (op == 63u) hasRetc = true;

                if ((t >> 31) == 0u && detail::IsSafeSingleDestOp(op) && len >= 3) {
                    uint32_t opTok = toks[i + 1];
                    uint32_t mask = (opTok >> 4) & 0xFu;
                    if ((opTok >> 31) == 0u &&
                        (opTok & 3u) == 2u &&
                        ((opTok >> 2) & 3u) == 0u &&
                        mask != 0u &&
                        ((opTok >> 12) & 0xFFu) == 0u &&
                        ((opTok >> 20) & 3u) == 1u &&
                        ((opTok >> 22) & 3u) == 0u) {
                        uint32_t dstReg = toks[i + 2];
                        uint32_t c0 = 0;
                        for (uint32_t c = 0; c < 4; ++c) { if (mask & (1u << c)) { c0 = c; break; } }
                        if (loopDepth == 0u) {
                            captureSites.push_back({ i + len, dstReg, c0 });
                        }
                        else if (loopDepth == 1u && loopBranchDepth == 0u && !hasLoopSrc) {
                            hasLoopSrc = true; loopSrcReg = dstReg; loopSrcComp = c0;
                        }
                    }
                }
            }
            i += len;
        }

        if (outInfo) {
            outInfo->oldTemps = oldTemps;
            outInfo->hasOut = hasOut;
            outInfo->hasUav = hasUav;
            outInfo->hasDepthOut = hasDepthOut;
            outInfo->hasDiscard = hasDiscard;
            outInfo->hasExtOut = hasExtOut;
        }

        if (firstExecIdx == 0 || retPositions.empty() || hasRetc) return Fail("Uygun exec/ret yapisi yok (retc veya bos)");
        if (targetTemps < 4 || maxTotalTemps < 4 || maxTotalTemps > 4095) return Fail("Gecersiz targetTemps");

        uint32_t effectiveTarget = targetTemps;
        if (minExtraTemps > 0u) {
            uint32_t withExtra = oldTemps + minExtraTemps + 2u;
            if (withExtra > effectiveTarget) effectiveTarget = withExtra;
        }
        if (effectiveTarget > maxTotalTemps) effectiveTarget = maxTotalTemps;

        if (dclTempsPos >= 0 && oldTemps >= effectiveTarget) return Fail("Zaten yeterli temp register var");
        if (progType == 5u && !hasUav) return Fail("CS icinde uygun UAV yok");
        if (progType == 1u && !hasOut) return Fail("VS/PS icinde uygun output yok"); // VS=1
        if (progType == 0u && !hasOut && !hasUav && !hasDepthOut && !hasDiscard) // PS=0
            return Fail("VS/PS icinde uygun output yok");

        uint32_t startReg = (dclTempsPos >= 0) ? oldTemps : 0u;
        uint32_t accReg = effectiveTarget - 2u;
        uint32_t condReg = effectiveTarget - 1u;
        uint32_t endDataReg = effectiveTarget - 3u;
        if (startReg > endDataReg) return Fail("Yeterli bos register araligi yok");

        if (!hasSeed) {
            if (progType == 5u) {
                uint32_t dclIn[2] = {
                    95u | (2u << 24),
                    2u | (0u << 2) | (0x1u << 4) | (34u << 12) | (0u << 20)
                };
                toks.insert(toks.begin() + firstExecIdx, dclIn, dclIn + 2);
                firstExecIdx += 2;
                for (size_t& rp : retPositions) rp += 2;
                for (auto& cs : captureSites) cs.insertPos += 2;
                for (auto& ls : loopEndSites) ls.insertPos += 2;
                hasSeed = true; seedType = 34u; seedHasIndex = false; seedReg = 0; seedComp = 0;
            }
            else {
                return Fail("Thread-bazli input seed yok");
            }
        }

        if (dclTempsPos >= 0) {
            toks[dclTempsPos + 1] = effectiveTarget;
        }
        else {
            uint32_t dcl[2] = { 104u | (2u << 24), effectiveTarget };
            toks.insert(toks.begin() + firstExecIdx, dcl, dcl + 2);
            firstExecIdx += 2;
            for (size_t& rp : retPositions) rp += 2;
            for (auto& cs : captureSites) cs.insertPos += 2;
            for (auto& ls : loopEndSites) ls.insertPos += 2;
        }

        uint32_t seedSwzCCCC = seedComp | (seedComp << 2) | (seedComp << 4) | (seedComp << 6);
        uint32_t seedOpSwzTok = 2u | (1u << 2) | (seedSwzCCCC << 4) | (seedType << 12) | ((seedHasIndex ? 1u : 0u) << 20);
        uint32_t seedOpSel1Tok = 2u | (2u << 2) | (seedComp << 4) | (seedType << 12) | ((seedHasIndex ? 1u : 0u) << 20);
        uint32_t uavReadTok = 2u | (1u << 2) | (0xE4u << 4) | (30u << 12) | (1u << 20);

        std::vector<uint32_t> prologue;
        if (useUavMode) {
            for (uint32_t r = startReg; r <= endDataReg; ++r) {
                prologue.push_back(54u | (8u << 24));
                prologue.push_back(detail::MakeTempWrite(r)); prologue.push_back(r);
                prologue.push_back(detail::MakeImm4Tok());
                prologue.push_back(0u); prologue.push_back(0u); prologue.push_back(0u); prologue.push_back(0u);
            }

            if (uavKind == 158u) {
                prologue.push_back(167u | (9u << 24));
                prologue.push_back(detail::MakeTempWrite(condReg, 0x3u)); prologue.push_back(condReg);
                prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(0u);
                prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(0u);
                prologue.push_back(uavReadTok); prologue.push_back(uavSlot);
            }
            else if (uavKind == 157u) {
                prologue.push_back(165u | (7u << 24));
                prologue.push_back(detail::MakeTempWrite(condReg, 0x3u)); prologue.push_back(condReg);
                prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(0u);
                prologue.push_back(uavReadTok); prologue.push_back(uavSlot);
            }
            else {
                prologue.push_back(163u | (10u << 24));
                prologue.push_back(detail::MakeTempWrite(condReg, 0x3u)); prologue.push_back(condReg);
                prologue.push_back(detail::MakeImm4Tok());
                prologue.push_back(0u); prologue.push_back(0u); prologue.push_back(0u); prologue.push_back(0u);
                prologue.push_back(uavReadTok); prologue.push_back(uavSlot);
            }

            prologue.push_back(32u | (7u << 24));
            prologue.push_back(detail::MakeTempWrite(condReg, 0x1u)); prologue.push_back(condReg);
            prologue.push_back(detail::MakeTempSel1(0u)); prologue.push_back(condReg);
            prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(0x7F79ABCDu);

            prologue.push_back(32u | (7u << 24));
            prologue.push_back(detail::MakeTempWrite(condReg, 0x8u)); prologue.push_back(condReg);
            prologue.push_back(detail::MakeTempSel1(1u)); prologue.push_back(condReg);
            prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(0x13572468u);

            prologue.push_back(1u | (7u << 24));
            prologue.push_back(detail::MakeTempWrite(condReg, 0x1u)); prologue.push_back(condReg);
            prologue.push_back(detail::MakeTempSel1(0u)); prologue.push_back(condReg);
            prologue.push_back(detail::MakeTempSel1(3u)); prologue.push_back(condReg);

            uint32_t andLen = 1u + 2u + (seedHasIndex ? 2u : 1u) + 2u;
            prologue.push_back(1u | (andLen << 24));
            prologue.push_back(detail::MakeTempWrite(condReg, 0x4u)); prologue.push_back(condReg);
            prologue.push_back(seedOpSel1Tok); if (seedHasIndex) prologue.push_back(seedReg);
            prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(255u);

            prologue.push_back(31u | (1u << 18) | (3u << 24));
            prologue.push_back(detail::MakeTempSel1(0u)); prologue.push_back(condReg);

            for (uint32_t r = startReg; r <= endDataReg; ++r) {
                uint32_t off = (r - startReg) * 13u;
                prologue.push_back(30u | (7u << 24));
                prologue.push_back(detail::MakeTempWrite(condReg, 0x2u)); prologue.push_back(condReg);
                prologue.push_back(detail::MakeTempSel1(2u)); prologue.push_back(condReg);
                prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(off);

                if (uavKind == 158u) {
                    prologue.push_back(167u | (9u << 24));
                    prologue.push_back(detail::MakeTempWrite(r)); prologue.push_back(r);
                    prologue.push_back(detail::MakeTempSel1(1u)); prologue.push_back(condReg);
                    prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(0u);
                    prologue.push_back(uavReadTok); prologue.push_back(uavSlot);
                }
                else if (uavKind == 157u) {
                    prologue.push_back(165u | (7u << 24));
                    prologue.push_back(detail::MakeTempWrite(r)); prologue.push_back(r);
                    prologue.push_back(detail::MakeTempSel1(1u)); prologue.push_back(condReg);
                    prologue.push_back(uavReadTok); prologue.push_back(uavSlot);
                }
                else {
                    prologue.push_back(163u | (7u << 24));
                    prologue.push_back(detail::MakeTempWrite(r)); prologue.push_back(r);
                    prologue.push_back(detail::MakeTempSwz(condReg, 0x55u)); prologue.push_back(condReg);
                    prologue.push_back(uavReadTok); prologue.push_back(uavSlot);
                }
            }
            prologue.push_back(21u | (1u << 24));
        }
        else {
            uint32_t instLen = 1u + 2u + (seedHasIndex ? 2u : 1u) + 5u;
            prologue.push_back(30u | (instLen << 24));
            prologue.push_back(detail::MakeTempWrite(startReg)); prologue.push_back(startReg);
            prologue.push_back(seedOpSwzTok); if (seedHasIndex) prologue.push_back(seedReg);
            prologue.push_back(detail::MakeImm4Tok());
            prologue.push_back(0x13579BDFu); prologue.push_back(0x2468ACE1u);
            prologue.push_back(0x31415927u); prologue.push_back(0x27182818u);

            for (uint32_t r = startReg + 1u; r <= endDataReg; ++r) {
                uint32_t opCode = (r & 1u) ? 87u : 30u; // tek=XOR, cift=IADD
                prologue.push_back(opCode | (10u << 24));
                prologue.push_back(detail::MakeTempWrite(r)); prologue.push_back(r);
                prologue.push_back(detail::MakeTempSwz(r - 1u)); prologue.push_back(r - 1u);
                prologue.push_back(detail::MakeImm4Tok());
                prologue.push_back(0x9E3779B9u * r);
                prologue.push_back(0x85EBCA6Bu * (r + 3u));
                prologue.push_back(0xC2B2AE35u ^ (r * 0x27D4EB2Fu));
                prologue.push_back(0x165667B1u + r * 1013904223u);
            }
        }

        std::vector<uint32_t> epilogue;
        {
            epilogue.push_back(54u | (5u << 24));
            epilogue.push_back(detail::MakeTempWrite(accReg)); epilogue.push_back(accReg);
            epilogue.push_back(detail::MakeTempSwz(startReg)); epilogue.push_back(startReg);

            for (uint32_t r = startReg + 1u; r <= endDataReg; ++r) {
                uint32_t opEpi = (r & 1u) ? 87u : 30u; // tek=XOR, cift=IADD
                epilogue.push_back(opEpi | (7u << 24));
                epilogue.push_back(detail::MakeTempWrite(accReg)); epilogue.push_back(accReg);
                epilogue.push_back(detail::MakeTempSwz(accReg)); epilogue.push_back(accReg);
                epilogue.push_back(detail::MakeTempSwz(r)); epilogue.push_back(r);
            }

            for (uint32_t comp = 1u; comp <= 3u; ++comp) {
                uint32_t compOp = (comp & 1u) ? 30u : 87u; // comp 1=IADD, 2=XOR, 3=IADD
                epilogue.push_back(compOp | (7u << 24));
                epilogue.push_back(detail::MakeTempWrite(accReg, 0x1u)); epilogue.push_back(accReg);
                epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(accReg);
                epilogue.push_back(detail::MakeTempSel1(comp)); epilogue.push_back(accReg);
            }

            auto EmitUavStoreAcc = [&]() {
                uint32_t uavTok = 2u | (0u << 2) | (0x1u << 4) | (30u << 12) | (1u << 20);
                if (uavKind == 158u) {
                    epilogue.push_back(168u | (9u << 24));
                    epilogue.push_back(uavTok); epilogue.push_back(uavSlot);
                    epilogue.push_back(detail::MakeImm1Tok()); epilogue.push_back(0u);
                    epilogue.push_back(detail::MakeImm1Tok()); epilogue.push_back(0u);
                    epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(accReg);
                }
                else if (uavKind == 157u) {
                    epilogue.push_back(166u | (7u << 24));
                    epilogue.push_back(uavTok); epilogue.push_back(uavSlot);
                    epilogue.push_back(detail::MakeImm1Tok()); epilogue.push_back(0u);
                    epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(accReg);
                }
                else {
                    uint32_t uavTokAll = 2u | (0u << 2) | (0xFu << 4) | (30u << 12) | (1u << 20);
                    epilogue.push_back(164u | (10u << 24));
                    epilogue.push_back(uavTokAll); epilogue.push_back(uavSlot);
                    epilogue.push_back(detail::MakeImm4Tok());
                    epilogue.push_back(0u); epilogue.push_back(0u); epilogue.push_back(0u); epilogue.push_back(0u);
                    epilogue.push_back(detail::MakeTempSwz(accReg, 0x00u)); epilogue.push_back(accReg);
                }
                };

            if (useUavMode) {
                epilogue.push_back(31u | (1u << 18) | (3u << 24));
                epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(condReg);
                EmitUavStoreAcc();
                epilogue.push_back(21u | (1u << 24));
            }
            else {
                epilogue.push_back(32u | (7u << 24));
                epilogue.push_back(detail::MakeTempWrite(condReg, 0x1u)); epilogue.push_back(condReg);
                epilogue.push_back(detail::MakeTempSel1(1u)); epilogue.push_back(accReg);
                epilogue.push_back(detail::MakeImm1Tok()); epilogue.push_back(0x9ABCDEF0u);

                epilogue.push_back(32u | (7u << 24));
                epilogue.push_back(detail::MakeTempWrite(condReg, 0x2u)); epilogue.push_back(condReg);
                epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(accReg);
                epilogue.push_back(detail::MakeImm1Tok()); epilogue.push_back(0x13572468u);

                epilogue.push_back(1u | (7u << 24));
                epilogue.push_back(detail::MakeTempWrite(condReg, 0x1u)); epilogue.push_back(condReg);
                epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(condReg);
                epilogue.push_back(detail::MakeTempSel1(1u)); epilogue.push_back(condReg);

                if (progType == 0u && !hasOut && !hasUav && !hasDepthOut && hasDiscard) { // PS=0
                    epilogue.push_back(13u | (1u << 18) | (3u << 24)); // discard_nz condReg.x
                    epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(condReg);
                }
                else {
                    epilogue.push_back(31u | (1u << 18) | (3u << 24));
                    epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(condReg);

                    if (progType == 5u || (!hasOut && hasUav)) {
                        EmitUavStoreAcc();
                    }
                    else if (hasOut) {
                        uint32_t outTok = 2u | (0u << 2) | ((outMask & 0xFu) << 4) | (2u << 12) | (1u << 20);
                        epilogue.push_back(54u | (5u << 24));
                        epilogue.push_back(outTok); epilogue.push_back(outReg);
                        epilogue.push_back(detail::MakeTempSwz(accReg, 0x00u)); epilogue.push_back(accReg);
                    }
                    else {
                        epilogue.push_back(54u | (4u << 24)); // mov oDepth*, accReg.x
                        epilogue.push_back(depthOutTok);
                        if ((depthOutTok & 3u) == 2u) {
                            epilogue.push_back(detail::MakeTempSwz(accReg, 0x00u)); epilogue.push_back(accReg);
                        }
                        else {
                            epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(accReg);
                        }
                    }

                    epilogue.push_back(21u | (1u << 24));
                }
            }
        }

        struct Ins { size_t pos; int order; std::vector<uint32_t> code; };
        std::vector<Ins> insertions;
        insertions.push_back({ firstExecIdx, 0, std::move(prologue) });

        if (!useUavMode && captureSites.size() >= 1u && endDataReg > startReg) {
            uint32_t regSlots = endDataReg - startReg;
            size_t siteCount = captureSites.size();
            std::vector<std::vector<uint32_t>> perSite(siteCount);
            for (uint32_t m = 0; m < regSlots; ++m) {
                size_t siteIdx = (size_t)((uint64_t)m * siteCount / regSlots);
                const auto& site = captureSites[siteIdx];
                uint32_t dstR = startReg + 1u + m;
                uint32_t c = site.srcComp;
                uint32_t swzCCCC = c | (c << 2) | (c << 4) | (c << 6);
                uint32_t opMix = (dstR & 1u) ? 30u : 87u; // tek=IADD, cift=XOR
                auto& v = perSite[siteIdx];
                v.push_back(opMix | (7u << 24));
                v.push_back(detail::MakeTempWrite(dstR)); v.push_back(dstR);
                v.push_back(detail::MakeTempSwz(dstR, 0x39u)); v.push_back(dstR); // .yzwx rotasyonu
                v.push_back(detail::MakeTempSwz(site.srcReg, swzCCCC)); v.push_back(site.srcReg);
            }
            for (size_t sIdx = 0; sIdx < siteCount; ++sIdx) {
                if (!perSite[sIdx].empty()) {
                    insertions.push_back({ captureSites[sIdx].insertPos, 1, std::move(perSite[sIdx]) });
                }
            }
        }

        if (!useUavMode && !loopEndSites.empty() && captureSites.size() < 2u && endDataReg >= startReg) {
            for (const auto& ls : loopEndSites) {
                std::vector<uint32_t> lmix;
                if (ls.hasSrc) {
                    uint32_t c = ls.srcComp;
                    uint32_t swzCCCC = c | (c << 2) | (c << 4) | (c << 6);
                    lmix.push_back(30u | (7u << 24)); // IADD
                    lmix.push_back(detail::MakeTempWrite(startReg)); lmix.push_back(startReg);
                    lmix.push_back(detail::MakeTempSwz(startReg, 0x39u)); lmix.push_back(startReg);
                    lmix.push_back(detail::MakeTempSwz(ls.srcReg, swzCCCC)); lmix.push_back(ls.srcReg);
                }
                else {
                    uint32_t xLen = 1u + 2u + 2u + (seedHasIndex ? 2u : 1u);
                    lmix.push_back(30u | (xLen << 24)); // IADD
                    lmix.push_back(detail::MakeTempWrite(startReg)); lmix.push_back(startReg);
                    lmix.push_back(detail::MakeTempSwz(startReg, 0x39u)); lmix.push_back(startReg);
                    lmix.push_back(seedOpSwzTok); if (seedHasIndex) lmix.push_back(seedReg);
                }
                for (uint32_t r = startReg + 1u; r <= endDataReg; ++r) {
                    uint32_t opLoop = (r & 1u) ? 30u : 87u; // tek=IADD, cift=XOR
                    lmix.push_back(opLoop | (7u << 24));
                    lmix.push_back(detail::MakeTempWrite(r)); lmix.push_back(r);
                    lmix.push_back(detail::MakeTempSwz(r, 0x39u)); lmix.push_back(r);
                    lmix.push_back(detail::MakeTempSwz(startReg)); lmix.push_back(startReg);
                }
                insertions.push_back({ ls.insertPos, 1, std::move(lmix) });
            }
        }

        for (size_t rp : retPositions) {
            insertions.push_back({ rp, 2, epilogue });
        }

        std::sort(insertions.begin(), insertions.end(), [](const Ins& a, const Ins& b) {
            if (a.pos != b.pos) return a.pos > b.pos;
            return a.order > b.order;
            });

        for (const auto& ins : insertions) {
            toks.insert(toks.begin() + ins.pos, ins.code.begin(), ins.code.end());
        }
        toks[1] = (uint32_t)toks.size();

        uint32_t newShexByteSize = (uint32_t)(toks.size() * 4);
        uint32_t headerBytes = 32u + chunkCount * 4u;
        uint32_t totalOutSize = headerBytes;
        for (uint32_t c = 0; c < chunkCount; ++c) {
            uint32_t origOff = chunkOffsets[c];
            if (origOff + 8 > srcSize) return Fail("Chunk header tasmasi");
            uint32_t origPayloadLen = 0;
            memcpy(&origPayloadLen, src + origOff + 4, 4);
            if ((uint64_t)origOff + 8ULL + origPayloadLen > srcSize) return Fail("Chunk payload tasmasi");
            totalOutSize += 8u + (((int)c == shexIdx) ? newShexByteSize : origPayloadLen);
        }

        outBytes.resize(totalOutSize);
        memcpy(outBytes.data(), src, headerBytes);

        uint32_t writeCursor = headerBytes;
        for (uint32_t c = 0; c < chunkCount; ++c) {
            uint32_t origOff = chunkOffsets[c];
            uint32_t origPayloadLen = 0;
            memcpy(&origPayloadLen, src + origOff + 4, 4);

            memcpy(outBytes.data() + 32 + c * 4, &writeCursor, 4);
            memcpy(outBytes.data() + writeCursor, src + origOff, 4);

            if ((int)c == shexIdx) {
                memcpy(outBytes.data() + writeCursor + 4, &newShexByteSize, 4);
                memcpy(outBytes.data() + writeCursor + 8, toks.data(), newShexByteSize);
                writeCursor += 8u + newShexByteSize;
            }
            else {
                memcpy(outBytes.data() + writeCursor + 4, &origPayloadLen, 4);
                memcpy(outBytes.data() + writeCursor + 8, src + origOff + 8, origPayloadLen);
                writeCursor += 8u + origPayloadLen;
            }
        }

        uint32_t newTotalSize = (uint32_t)outBytes.size();
        memcpy(outBytes.data() + 24, &newTotalSize, 4);

        uint32_t newHash[4] = {};
        ComputeDxbcChecksum(outBytes.data(), outBytes.size(), newHash);
        memcpy(outBytes.data() + 4, newHash, 16);

        if (outInfo) {
            outInfo->oldTemps = oldTemps;
            outInfo->newTemps = effectiveTarget;
            outInfo->captureCount = (uint32_t)captureSites.size();
            outInfo->loopCount = (uint32_t)loopEndSites.size();
        }
        if (errMsg) *errMsg = nullptr;
        return true;
    }

=======
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
#include <algorithm>

namespace DxbcPatcher {

    struct PatchInfo {
        uint32_t oldTemps = 0;
        uint32_t newTemps = 0;
        uint32_t captureCount = 0;
        uint32_t loopCount = 0;
        bool hasOut = false;
        bool hasUav = false;
        bool hasDepthOut = false;
        bool hasDiscard = false;
        bool hasExtOut = false;
    };

    namespace detail {
        inline uint32_t RotL(uint32_t x, uint32_t n) { return (x << n) | (x >> (32 - n)); }

        inline void Md5Transform(uint32_t state[4], const uint8_t block[64]) {
            uint32_t x[16];
            memcpy(x, block, 64);
            uint32_t a = state[0], b = state[1], c = state[2], d = state[3];

            static const uint32_t k[64] = {
                0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
                0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
                0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
                0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
                0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
                0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
                0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
                0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
            };
            static const uint32_t s[64] = {
                7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
                5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
                4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
                6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
            };
            for (int i = 0; i < 64; ++i) {
                uint32_t f, g;
                if (i < 16) { f = (b & c) | ((~b) & d); g = i; }
                else if (i < 32) { f = (d & b) | ((~d) & c); g = (5 * i + 1) & 15; }
                else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
                else { f = c ^ (b | (~d)); g = (7 * i) & 15; }
                uint32_t temp = d;
                d = c;
                c = b;
                b = b + RotL(a + f + k[i] + x[g], s[i]);
                a = temp;
            }
            state[0] += a; state[1] += b; state[2] += c; state[3] += d;
        }

        inline bool IsDeclOpcode(uint32_t op, bool inDeclSection) {
            if (inDeclSection && op == 53u) return true;
            if (op >= 88u && op <= 106u) return true;
            if (op >= 143u && op <= 162u) return true;
            if (op == 211u) return true;
            return false;
        }

        inline bool IsSafeSingleDestOp(uint32_t op) {
            switch (op) {
            case 0u: case 1u: case 11u: case 12u: case 14u: case 15u: case 16u: case 17u:
            case 24u: case 25u: case 26u: case 27u: case 28u: case 29u: case 30u:
            case 33u: case 34u: case 35u: case 36u: case 37u: case 39u: case 40u:
            case 41u: case 42u: case 43u: case 45u: case 46u: case 47u: case 49u:
            case 50u: case 51u: case 52u: case 54u: case 55u: case 56u: case 57u:
            case 59u: case 60u: case 61u: case 64u: case 65u: case 66u: case 67u:
            case 68u: case 69u: case 70u: case 71u: case 72u: case 73u: case 74u:
            case 75u: case 79u: case 80u: case 82u: case 83u: case 84u: case 85u:
            case 86u: case 87u:
                return true;
            default:
                return false;
            }
        }

        inline uint32_t MakeTempWrite(uint32_t reg, uint32_t mask = 0xFu) {
            (void)reg;
            return 2u | (0u << 2) | ((mask & 0xFu) << 4) | (0u << 12) | (1u << 20);
        }
        inline uint32_t MakeTempSwz(uint32_t reg, uint32_t swz = 0xE4u) {
            (void)reg;
            return 2u | (1u << 2) | ((swz & 0xFFu) << 4) | (0u << 12) | (1u << 20);
        }
        inline uint32_t MakeTempSel1(uint32_t comp) {
            return 2u | (2u << 2) | ((comp & 3u) << 4) | (0u << 12) | (1u << 20);
        }
        inline uint32_t MakeImm4Tok() { return 2u | (4u << 12); }
        inline uint32_t MakeImm1Tok() { return 1u | (4u << 12); }
    }

    inline bool ComputeDxbcChecksum(const uint8_t* data, size_t size, uint32_t outHash[4]) {
        if (!data || size < 32) return false;
        uint32_t state[4] = { 0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u };

        const uint8_t* body = data + 20;
        uint32_t bodySize = (uint32_t)(size - 20);
        uint32_t dwBits = bodySize * 8u;

        uint32_t fullBytes = bodySize & ~63u;
        for (uint32_t off = 0; off < fullBytes; off += 64) {
            detail::Md5Transform(state, body + off);
        }

        uint32_t lastLen = bodySize - fullBytes;
        const uint8_t* lastPtr = body + fullBytes;
        uint8_t blk[64];

        if (lastLen >= 56) {
            memset(blk, 0, 64);
            memcpy(blk, lastPtr, lastLen);
            blk[lastLen] = 0x80;
            detail::Md5Transform(state, blk);

            memset(blk, 0, 64);
            memcpy(blk, &dwBits, 4);
            uint32_t w15 = (dwBits >> 2) | 1u;
            memcpy(blk + 60, &w15, 4);
            detail::Md5Transform(state, blk);
        }
        else {
            memset(blk, 0, 64);
            memcpy(blk, &dwBits, 4);
            if (lastLen > 0) memcpy(blk + 4, lastPtr, lastLen);
            blk[4 + lastLen] = 0x80;
            uint32_t w15 = (dwBits >> 2) | 1u;
            memcpy(blk + 60, &w15, 4);
            detail::Md5Transform(state, blk);
        }

        memcpy(outHash, state, 16);
        return true;
    }

    inline bool VerifyDxbcChecksum(const void* data, size_t size) {
        uint32_t h[4] = {};
        if (!ComputeDxbcChecksum((const uint8_t*)data, size, h)) return false;
        return memcmp(h, (const uint8_t*)data + 4, 16) == 0;
    }

    inline bool PatchDxbcForOccupancy(const void* srcBytes, size_t srcSize,
        std::vector<uint8_t>& outBytes, uint32_t targetTemps = 62,
        const char** errMsg = nullptr, bool forcePsStyle = false,
        uint32_t minExtraTemps = 0, uint32_t maxTotalTemps = 128,
        PatchInfo* outInfo = nullptr) {

        auto Fail = [&](const char* msg) {
            if (errMsg) *errMsg = msg;
            return false;
            };

        if (!srcBytes || srcSize < 36) return Fail("Gecersiz DXBC boyutu");
        const uint8_t* src = (const uint8_t*)srcBytes;
        if (memcmp(src, "DXBC", 4) != 0) return Fail("DXBC imzasi yok");
        if (!VerifyDxbcChecksum(src, srcSize)) return Fail("Orijinal DXBC checksum dogrulanamadi");

        uint32_t chunkCount = 0;
        memcpy(&chunkCount, src + 28, 4);
        if (chunkCount == 0 || 32 + chunkCount * 4 > srcSize) return Fail("Bozuk chunk tablosu");

        std::vector<uint32_t> chunkOffsets(chunkCount);
        memcpy(chunkOffsets.data(), src + 32, chunkCount * 4);

        int shexIdx = -1;
        for (uint32_t i = 0; i < chunkCount; ++i) {
            uint32_t off = chunkOffsets[i];
            if (off + 8 > srcSize) return Fail("Chunk offset tasmasi");
            if (memcmp(src + off, "SHEX", 4) == 0 || memcmp(src + off, "SHDR", 4) == 0) {
                shexIdx = (int)i;
                break;
            }
        }
        if (shexIdx < 0) return Fail("SHEX/SHDR chunk bulunamadi");

        uint32_t shexOff = chunkOffsets[shexIdx];
        uint32_t shexByteSize = 0;
        memcpy(&shexByteSize, src + shexOff + 4, 4);
        if (shexOff + 8 + shexByteSize > srcSize || (shexByteSize % 4) != 0 || shexByteSize < 8)
            return Fail("Bozuk SHEX boyutu");

        std::vector<uint32_t> toks(shexByteSize / 4);
        memcpy(toks.data(), src + shexOff + 8, shexByteSize);

        // D3D10_SB_PIXEL_SHADER = 0, D3D10_SB_VERTEX_SHADER = 1, D3D11_SB_COMPUTE_SHADER = 5
        uint32_t progType = (toks[0] >> 16) & 0xFFFFu;
        uint32_t majorVer = (toks[0] >> 4) & 0xFu;
        uint32_t minorVer = toks[0] & 0xFu;
        if (majorVer < 4u || majorVer > 5u || (majorVer == 5u && minorVer > 0u))
            return Fail("Desteklenmeyen shader modeli (SM 4.x/5.0 disi)");
        if (progType != 0u && progType != 1u && progType != 5u)
            return Fail("Atlanan shader tipi (GS/HS/DS)");

        bool useUavMode = (progType == 5u && !forcePsStyle);

        int dclTempsPos = -1;
        uint32_t oldTemps = 0;
        size_t firstExecIdx = 0;
        bool inDecl = true;

        bool hasSeed = false;
        int seedPrio = 0;
        uint32_t seedType = 0, seedReg = 0, seedComp = 0;
        bool seedHasIndex = false;

        bool hasOut = false;
        uint32_t outReg = 0, outMask = 0xFu;

        bool hasDepthOut = false;
        uint32_t depthOutTok = 0;
        bool hasExtOut = false;
        bool hasDiscard = false;

        bool hasUav = false;
        int uavPrio = 0;
        uint32_t uavSlot = 0, uavKind = 0;

        std::vector<size_t> retPositions;
        bool hasRetc = false;

        struct CaptureSite { size_t insertPos; uint32_t srcReg; uint32_t srcComp; };
        std::vector<CaptureSite> captureSites;

        struct LoopEndSite { size_t insertPos; uint32_t srcReg; uint32_t srcComp; bool hasSrc; };
        std::vector<LoopEndSite> loopEndSites;
        uint32_t loopDepth = 0;
        uint32_t loopBranchDepth = 0;
        bool hasLoopSrc = false;
        uint32_t loopSrcReg = 0, loopSrcComp = 0;

        size_t i = 2;
        while (i < toks.size()) {
            uint32_t t = toks[i];
            uint32_t op = t & 0x7FFu;
            uint32_t len = (op == 53u) ? ((i + 1 < toks.size()) ? toks[i + 1] : 0u) : ((t >> 24) & 0x7Fu);
            if (len == 0 || i + len > toks.size()) return Fail("Bozuk instruction uzunlugu");

            if (inDecl) {
                if (detail::IsDeclOpcode(op, true)) {
                    if (op == 104u && len >= 2) {
                        dclTempsPos = (int)i;
                        oldTemps = toks[i + 1];
                    }
                    else if ((op == 95u || op == 96u || op == 97u || op == 98u || op == 99u || op == 100u) && len >= 2) {
                        uint32_t opTok = toks[i + 1];
                        uint32_t opType = (opTok >> 12) & 0xFFu;
                        uint32_t dim = (opTok >> 20) & 0x3u;
                        uint32_t mask = (opTok >> 4) & 0xFu;
                        uint32_t comp = 0;
                        for (uint32_t c = 0; c < 4; ++c) { if (mask & (1u << c)) { comp = c; break; } }

                        if ((opTok >> 31) == 0u && ((opTok & 3u) == 2u || (opTok & 3u) == 1u)) {
                            if ((opType == 32u || opType == 34u || opType == 36u) && dim == 0u && seedPrio < 4) {
                                hasSeed = true; seedPrio = 4; seedType = opType; seedHasIndex = false; seedReg = 0;
                                seedComp = ((opTok & 3u) == 1u) ? 0u : comp;
                            }
                            else if ((opTok & 3u) == 2u && opType == 1u && dim == 1u && len >= 3 && mask != 0u) {
                                int prio = 1;
                                if (op == 100u) {
                                    prio = (len >= 4 && toks[i + len - 1] == 1u) ? 4 : 2; // SV_Position > diger PS SIV
                                }
                                else if (op == 98u && (((t >> 11) & 0xFu) != 1u)) {
                                    prio = 3; // constant olmayan PS input
                                }
                                if (prio > seedPrio) {
                                    hasSeed = true; seedPrio = prio; seedType = 1u; seedHasIndex = true; seedReg = toks[i + 2]; seedComp = comp;
                                }
                            }
                        }
                    }
                    else if ((op == 101u || op == 103u) && len >= 2) {
                        uint32_t opTok = toks[i + 1];
                        uint32_t opType = (opTok >> 12) & 0xFFu;
                        uint32_t dim = (opTok >> 20) & 0x3u;
                        uint32_t mask = (opTok >> 4) & 0xFu;
                        if ((opTok >> 31) == 0u && (opTok & 3u) == 2u && opType == 2u && dim == 1u && len >= 3 && mask != 0u) {
                            uint32_t r = toks[i + 2];
                            if (!hasOut || r == 0u) { hasOut = true; outReg = r; outMask = mask; }
                        }
                        else if (op == 101u && len == 2 && (opTok >> 31) == 0u &&
                            ((opTok & 3u) == 1u || (opTok & 3u) == 2u) && dim == 0u &&
                            (opType == 12u || opType == 38u || opType == 39u)) {
                            hasDepthOut = true;
                            depthOutTok = opTok;
                        }
                        else if ((opTok >> 31) == 1u && opType == 2u) {
                            hasExtOut = true;
                        }
                    }
                    else if ((op == 156u || op == 157u || op == 158u) && len >= 3) {
                        uint32_t opTok = toks[i + 1];
                        uint32_t opType = (opTok >> 12) & 0xFFu;
                        uint32_t dim = (opTok >> 20) & 0x3u;
                        if ((opTok >> 31) == 0u && opType == 30u && dim == 1u) {
                            int prio = (op == 157u) ? 4
                                : (op == 158u && len >= 4 && toks[i + 3] >= 16u) ? 3
                                : (op == 158u) ? 2 : 1;
                            if (!hasUav || prio > uavPrio) {
                                hasUav = true; uavPrio = prio; uavSlot = toks[i + 2]; uavKind = op;
                            }
                        }
                    }
                }
                else {
                    inDecl = false;
                    firstExecIdx = i;
                }
            }

            if (!inDecl) {
                if (op == 44u) break; // LABEL: subrutinlere (call/ret) dokunma
                if (op == 13u) hasDiscard = true;

                if (op == 48u) {
                    if (loopDepth == 0u) { hasLoopSrc = false; loopBranchDepth = 0u; }
                    ++loopDepth;
                }
                else if (op == 22u && loopDepth > 0u) {
                    if (loopDepth == 1u) {
                        loopEndSites.push_back({ i, loopSrcReg, loopSrcComp, hasLoopSrc });
                    }
                    --loopDepth;
                }
                else if (loopDepth == 1u) {
                    if (op == 31u || op == 76u) ++loopBranchDepth; // IF / SWITCH
                    else if ((op == 21u || op == 23u) && loopBranchDepth > 0u) --loopBranchDepth; // ENDIF / ENDSWITCH
                }

                if (op == 62u) retPositions.push_back(i);
                if (op == 63u) hasRetc = true;

                if ((t >> 31) == 0u && detail::IsSafeSingleDestOp(op) && len >= 3) {
                    uint32_t opTok = toks[i + 1];
                    uint32_t mask = (opTok >> 4) & 0xFu;
                    if ((opTok >> 31) == 0u &&
                        (opTok & 3u) == 2u &&
                        ((opTok >> 2) & 3u) == 0u &&
                        mask != 0u &&
                        ((opTok >> 12) & 0xFFu) == 0u &&
                        ((opTok >> 20) & 3u) == 1u &&
                        ((opTok >> 22) & 3u) == 0u) {
                        uint32_t dstReg = toks[i + 2];
                        uint32_t c0 = 0;
                        for (uint32_t c = 0; c < 4; ++c) { if (mask & (1u << c)) { c0 = c; break; } }
                        if (loopDepth == 0u) {
                            captureSites.push_back({ i + len, dstReg, c0 });
                        }
                        else if (loopDepth == 1u && loopBranchDepth == 0u && !hasLoopSrc) {
                            hasLoopSrc = true; loopSrcReg = dstReg; loopSrcComp = c0;
                        }
                    }
                }
            }
            i += len;
        }

        if (outInfo) {
            outInfo->oldTemps = oldTemps;
            outInfo->hasOut = hasOut;
            outInfo->hasUav = hasUav;
            outInfo->hasDepthOut = hasDepthOut;
            outInfo->hasDiscard = hasDiscard;
            outInfo->hasExtOut = hasExtOut;
        }

        if (firstExecIdx == 0 || retPositions.empty() || hasRetc) return Fail("Uygun exec/ret yapisi yok (retc veya bos)");
        if (targetTemps < 4 || maxTotalTemps < 4 || maxTotalTemps > 4095) return Fail("Gecersiz targetTemps");

        uint32_t effectiveTarget = targetTemps;
        if (minExtraTemps > 0u) {
            uint32_t withExtra = oldTemps + minExtraTemps + 2u;
            if (withExtra > effectiveTarget) effectiveTarget = withExtra;
        }
        if (effectiveTarget > maxTotalTemps) effectiveTarget = maxTotalTemps;

        if (dclTempsPos >= 0 && oldTemps >= effectiveTarget) return Fail("Zaten yeterli temp register var");
        if (progType == 5u && !hasUav) return Fail("CS icinde uygun UAV yok");
        if (progType == 1u && !hasOut) return Fail("VS/PS icinde uygun output yok"); // VS=1
        if (progType == 0u && !hasOut && !hasUav && !hasDepthOut && !hasDiscard) // PS=0
            return Fail("VS/PS icinde uygun output yok");

        uint32_t startReg = (dclTempsPos >= 0) ? oldTemps : 0u;
        uint32_t accReg = effectiveTarget - 2u;
        uint32_t condReg = effectiveTarget - 1u;
        uint32_t endDataReg = effectiveTarget - 3u;
        if (startReg > endDataReg) return Fail("Yeterli bos register araligi yok");

        if (!hasSeed) {
            if (progType == 5u) {
                uint32_t dclIn[2] = {
                    95u | (2u << 24),
                    2u | (0u << 2) | (0x1u << 4) | (34u << 12) | (0u << 20)
                };
                toks.insert(toks.begin() + firstExecIdx, dclIn, dclIn + 2);
                firstExecIdx += 2;
                for (size_t& rp : retPositions) rp += 2;
                for (auto& cs : captureSites) cs.insertPos += 2;
                for (auto& ls : loopEndSites) ls.insertPos += 2;
                hasSeed = true; seedType = 34u; seedHasIndex = false; seedReg = 0; seedComp = 0;
            }
            else {
                return Fail("Thread-bazli input seed yok");
            }
        }

        if (dclTempsPos >= 0) {
            toks[dclTempsPos + 1] = effectiveTarget;
        }
        else {
            uint32_t dcl[2] = { 104u | (2u << 24), effectiveTarget };
            toks.insert(toks.begin() + firstExecIdx, dcl, dcl + 2);
            firstExecIdx += 2;
            for (size_t& rp : retPositions) rp += 2;
            for (auto& cs : captureSites) cs.insertPos += 2;
            for (auto& ls : loopEndSites) ls.insertPos += 2;
        }

        uint32_t seedSwzCCCC = seedComp | (seedComp << 2) | (seedComp << 4) | (seedComp << 6);
        uint32_t seedOpSwzTok = 2u | (1u << 2) | (seedSwzCCCC << 4) | (seedType << 12) | ((seedHasIndex ? 1u : 0u) << 20);
        uint32_t seedOpSel1Tok = 2u | (2u << 2) | (seedComp << 4) | (seedType << 12) | ((seedHasIndex ? 1u : 0u) << 20);
        uint32_t uavReadTok = 2u | (1u << 2) | (0xE4u << 4) | (30u << 12) | (1u << 20);

        std::vector<uint32_t> prologue;
        if (useUavMode) {
            for (uint32_t r = startReg; r <= endDataReg; ++r) {
                prologue.push_back(54u | (8u << 24));
                prologue.push_back(detail::MakeTempWrite(r)); prologue.push_back(r);
                prologue.push_back(detail::MakeImm4Tok());
                prologue.push_back(0u); prologue.push_back(0u); prologue.push_back(0u); prologue.push_back(0u);
            }

            if (uavKind == 158u) {
                prologue.push_back(167u | (9u << 24));
                prologue.push_back(detail::MakeTempWrite(condReg, 0x3u)); prologue.push_back(condReg);
                prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(0u);
                prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(0u);
                prologue.push_back(uavReadTok); prologue.push_back(uavSlot);
            }
            else if (uavKind == 157u) {
                prologue.push_back(165u | (7u << 24));
                prologue.push_back(detail::MakeTempWrite(condReg, 0x3u)); prologue.push_back(condReg);
                prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(0u);
                prologue.push_back(uavReadTok); prologue.push_back(uavSlot);
            }
            else {
                prologue.push_back(163u | (10u << 24));
                prologue.push_back(detail::MakeTempWrite(condReg, 0x3u)); prologue.push_back(condReg);
                prologue.push_back(detail::MakeImm4Tok());
                prologue.push_back(0u); prologue.push_back(0u); prologue.push_back(0u); prologue.push_back(0u);
                prologue.push_back(uavReadTok); prologue.push_back(uavSlot);
            }

            prologue.push_back(32u | (7u << 24));
            prologue.push_back(detail::MakeTempWrite(condReg, 0x1u)); prologue.push_back(condReg);
            prologue.push_back(detail::MakeTempSel1(0u)); prologue.push_back(condReg);
            prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(0x7F79ABCDu);

            prologue.push_back(32u | (7u << 24));
            prologue.push_back(detail::MakeTempWrite(condReg, 0x8u)); prologue.push_back(condReg);
            prologue.push_back(detail::MakeTempSel1(1u)); prologue.push_back(condReg);
            prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(0x13572468u);

            prologue.push_back(1u | (7u << 24));
            prologue.push_back(detail::MakeTempWrite(condReg, 0x1u)); prologue.push_back(condReg);
            prologue.push_back(detail::MakeTempSel1(0u)); prologue.push_back(condReg);
            prologue.push_back(detail::MakeTempSel1(3u)); prologue.push_back(condReg);

            uint32_t andLen = 1u + 2u + (seedHasIndex ? 2u : 1u) + 2u;
            prologue.push_back(1u | (andLen << 24));
            prologue.push_back(detail::MakeTempWrite(condReg, 0x4u)); prologue.push_back(condReg);
            prologue.push_back(seedOpSel1Tok); if (seedHasIndex) prologue.push_back(seedReg);
            prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(255u);

            prologue.push_back(31u | (1u << 18) | (3u << 24));
            prologue.push_back(detail::MakeTempSel1(0u)); prologue.push_back(condReg);

            for (uint32_t r = startReg; r <= endDataReg; ++r) {
                uint32_t off = (r - startReg) * 13u;
                prologue.push_back(30u | (7u << 24));
                prologue.push_back(detail::MakeTempWrite(condReg, 0x2u)); prologue.push_back(condReg);
                prologue.push_back(detail::MakeTempSel1(2u)); prologue.push_back(condReg);
                prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(off);

                if (uavKind == 158u) {
                    prologue.push_back(167u | (9u << 24));
                    prologue.push_back(detail::MakeTempWrite(r)); prologue.push_back(r);
                    prologue.push_back(detail::MakeTempSel1(1u)); prologue.push_back(condReg);
                    prologue.push_back(detail::MakeImm1Tok()); prologue.push_back(0u);
                    prologue.push_back(uavReadTok); prologue.push_back(uavSlot);
                }
                else if (uavKind == 157u) {
                    prologue.push_back(165u | (7u << 24));
                    prologue.push_back(detail::MakeTempWrite(r)); prologue.push_back(r);
                    prologue.push_back(detail::MakeTempSel1(1u)); prologue.push_back(condReg);
                    prologue.push_back(uavReadTok); prologue.push_back(uavSlot);
                }
                else {
                    prologue.push_back(163u | (7u << 24));
                    prologue.push_back(detail::MakeTempWrite(r)); prologue.push_back(r);
                    prologue.push_back(detail::MakeTempSwz(condReg, 0x55u)); prologue.push_back(condReg);
                    prologue.push_back(uavReadTok); prologue.push_back(uavSlot);
                }
            }
            prologue.push_back(21u | (1u << 24));
        }
        else {
            uint32_t instLen = 1u + 2u + (seedHasIndex ? 2u : 1u) + 5u;
            prologue.push_back(30u | (instLen << 24));
            prologue.push_back(detail::MakeTempWrite(startReg)); prologue.push_back(startReg);
            prologue.push_back(seedOpSwzTok); if (seedHasIndex) prologue.push_back(seedReg);
            prologue.push_back(detail::MakeImm4Tok());
            prologue.push_back(0x13579BDFu); prologue.push_back(0x2468ACE1u);
            prologue.push_back(0x31415927u); prologue.push_back(0x27182818u);

            for (uint32_t r = startReg + 1u; r <= endDataReg; ++r) {
                uint32_t opCode = (r & 1u) ? 87u : 30u; // tek=XOR, cift=IADD
                prologue.push_back(opCode | (10u << 24));
                prologue.push_back(detail::MakeTempWrite(r)); prologue.push_back(r);
                prologue.push_back(detail::MakeTempSwz(r - 1u)); prologue.push_back(r - 1u);
                prologue.push_back(detail::MakeImm4Tok());
                prologue.push_back(0x9E3779B9u * r);
                prologue.push_back(0x85EBCA6Bu * (r + 3u));
                prologue.push_back(0xC2B2AE35u ^ (r * 0x27D4EB2Fu));
                prologue.push_back(0x165667B1u + r * 1013904223u);
            }
        }

        std::vector<uint32_t> epilogue;
        {
            epilogue.push_back(54u | (5u << 24));
            epilogue.push_back(detail::MakeTempWrite(accReg)); epilogue.push_back(accReg);
            epilogue.push_back(detail::MakeTempSwz(startReg)); epilogue.push_back(startReg);

            for (uint32_t r = startReg + 1u; r <= endDataReg; ++r) {
                uint32_t opEpi = (r & 1u) ? 87u : 30u; // tek=XOR, cift=IADD
                epilogue.push_back(opEpi | (7u << 24));
                epilogue.push_back(detail::MakeTempWrite(accReg)); epilogue.push_back(accReg);
                epilogue.push_back(detail::MakeTempSwz(accReg)); epilogue.push_back(accReg);
                epilogue.push_back(detail::MakeTempSwz(r)); epilogue.push_back(r);
            }

            for (uint32_t comp = 1u; comp <= 3u; ++comp) {
                uint32_t compOp = (comp & 1u) ? 30u : 87u; // comp 1=IADD, 2=XOR, 3=IADD
                epilogue.push_back(compOp | (7u << 24));
                epilogue.push_back(detail::MakeTempWrite(accReg, 0x1u)); epilogue.push_back(accReg);
                epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(accReg);
                epilogue.push_back(detail::MakeTempSel1(comp)); epilogue.push_back(accReg);
            }

            auto EmitUavStoreAcc = [&]() {
                uint32_t uavTok = 2u | (0u << 2) | (0x1u << 4) | (30u << 12) | (1u << 20);
                if (uavKind == 158u) {
                    epilogue.push_back(168u | (9u << 24));
                    epilogue.push_back(uavTok); epilogue.push_back(uavSlot);
                    epilogue.push_back(detail::MakeImm1Tok()); epilogue.push_back(0u);
                    epilogue.push_back(detail::MakeImm1Tok()); epilogue.push_back(0u);
                    epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(accReg);
                }
                else if (uavKind == 157u) {
                    epilogue.push_back(166u | (7u << 24));
                    epilogue.push_back(uavTok); epilogue.push_back(uavSlot);
                    epilogue.push_back(detail::MakeImm1Tok()); epilogue.push_back(0u);
                    epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(accReg);
                }
                else {
                    uint32_t uavTokAll = 2u | (0u << 2) | (0xFu << 4) | (30u << 12) | (1u << 20);
                    epilogue.push_back(164u | (10u << 24));
                    epilogue.push_back(uavTokAll); epilogue.push_back(uavSlot);
                    epilogue.push_back(detail::MakeImm4Tok());
                    epilogue.push_back(0u); epilogue.push_back(0u); epilogue.push_back(0u); epilogue.push_back(0u);
                    epilogue.push_back(detail::MakeTempSwz(accReg, 0x00u)); epilogue.push_back(accReg);
                }
                };

            if (useUavMode) {
                epilogue.push_back(31u | (1u << 18) | (3u << 24));
                epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(condReg);
                EmitUavStoreAcc();
                epilogue.push_back(21u | (1u << 24));
            }
            else {
                epilogue.push_back(32u | (7u << 24));
                epilogue.push_back(detail::MakeTempWrite(condReg, 0x1u)); epilogue.push_back(condReg);
                epilogue.push_back(detail::MakeTempSel1(1u)); epilogue.push_back(accReg);
                epilogue.push_back(detail::MakeImm1Tok()); epilogue.push_back(0x9ABCDEF0u);

                epilogue.push_back(32u | (7u << 24));
                epilogue.push_back(detail::MakeTempWrite(condReg, 0x2u)); epilogue.push_back(condReg);
                epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(accReg);
                epilogue.push_back(detail::MakeImm1Tok()); epilogue.push_back(0x13572468u);

                epilogue.push_back(1u | (7u << 24));
                epilogue.push_back(detail::MakeTempWrite(condReg, 0x1u)); epilogue.push_back(condReg);
                epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(condReg);
                epilogue.push_back(detail::MakeTempSel1(1u)); epilogue.push_back(condReg);

                if (progType == 0u && !hasOut && !hasUav && !hasDepthOut && hasDiscard) { // PS=0
                    epilogue.push_back(13u | (1u << 18) | (3u << 24)); // discard_nz condReg.x
                    epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(condReg);
                }
                else {
                    epilogue.push_back(31u | (1u << 18) | (3u << 24));
                    epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(condReg);

                    if (progType == 5u || (!hasOut && hasUav)) {
                        EmitUavStoreAcc();
                    }
                    else if (hasOut) {
                        uint32_t outTok = 2u | (0u << 2) | ((outMask & 0xFu) << 4) | (2u << 12) | (1u << 20);
                        epilogue.push_back(54u | (5u << 24));
                        epilogue.push_back(outTok); epilogue.push_back(outReg);
                        epilogue.push_back(detail::MakeTempSwz(accReg, 0x00u)); epilogue.push_back(accReg);
                    }
                    else {
                        epilogue.push_back(54u | (4u << 24)); // mov oDepth*, accReg.x
                        epilogue.push_back(depthOutTok);
                        if ((depthOutTok & 3u) == 2u) {
                            epilogue.push_back(detail::MakeTempSwz(accReg, 0x00u)); epilogue.push_back(accReg);
                        }
                        else {
                            epilogue.push_back(detail::MakeTempSel1(0u)); epilogue.push_back(accReg);
                        }
                    }

                    epilogue.push_back(21u | (1u << 24));
                }
            }
        }

        struct Ins { size_t pos; int order; std::vector<uint32_t> code; };
        std::vector<Ins> insertions;
        insertions.push_back({ firstExecIdx, 0, std::move(prologue) });

        if (!useUavMode && captureSites.size() >= 1u && endDataReg > startReg) {
            uint32_t regSlots = endDataReg - startReg;
            size_t siteCount = captureSites.size();
            std::vector<std::vector<uint32_t>> perSite(siteCount);
            for (uint32_t m = 0; m < regSlots; ++m) {
                size_t siteIdx = (size_t)((uint64_t)m * siteCount / regSlots);
                const auto& site = captureSites[siteIdx];
                uint32_t dstR = startReg + 1u + m;
                uint32_t c = site.srcComp;
                uint32_t swzCCCC = c | (c << 2) | (c << 4) | (c << 6);
                uint32_t opMix = (dstR & 1u) ? 30u : 87u; // tek=IADD, cift=XOR
                auto& v = perSite[siteIdx];
                v.push_back(opMix | (7u << 24));
                v.push_back(detail::MakeTempWrite(dstR)); v.push_back(dstR);
                v.push_back(detail::MakeTempSwz(dstR, 0x39u)); v.push_back(dstR); // .yzwx rotasyonu
                v.push_back(detail::MakeTempSwz(site.srcReg, swzCCCC)); v.push_back(site.srcReg);
            }
            for (size_t sIdx = 0; sIdx < siteCount; ++sIdx) {
                if (!perSite[sIdx].empty()) {
                    insertions.push_back({ captureSites[sIdx].insertPos, 1, std::move(perSite[sIdx]) });
                }
            }
        }

        if (!useUavMode && !loopEndSites.empty() && captureSites.size() < 2u && endDataReg >= startReg) {
            for (const auto& ls : loopEndSites) {
                std::vector<uint32_t> lmix;
                if (ls.hasSrc) {
                    uint32_t c = ls.srcComp;
                    uint32_t swzCCCC = c | (c << 2) | (c << 4) | (c << 6);
                    lmix.push_back(30u | (7u << 24)); // IADD
                    lmix.push_back(detail::MakeTempWrite(startReg)); lmix.push_back(startReg);
                    lmix.push_back(detail::MakeTempSwz(startReg, 0x39u)); lmix.push_back(startReg);
                    lmix.push_back(detail::MakeTempSwz(ls.srcReg, swzCCCC)); lmix.push_back(ls.srcReg);
                }
                else {
                    uint32_t xLen = 1u + 2u + 2u + (seedHasIndex ? 2u : 1u);
                    lmix.push_back(30u | (xLen << 24)); // IADD
                    lmix.push_back(detail::MakeTempWrite(startReg)); lmix.push_back(startReg);
                    lmix.push_back(detail::MakeTempSwz(startReg, 0x39u)); lmix.push_back(startReg);
                    lmix.push_back(seedOpSwzTok); if (seedHasIndex) lmix.push_back(seedReg);
                }
                for (uint32_t r = startReg + 1u; r <= endDataReg; ++r) {
                    uint32_t opLoop = (r & 1u) ? 30u : 87u; // tek=IADD, cift=XOR
                    lmix.push_back(opLoop | (7u << 24));
                    lmix.push_back(detail::MakeTempWrite(r)); lmix.push_back(r);
                    lmix.push_back(detail::MakeTempSwz(r, 0x39u)); lmix.push_back(r);
                    lmix.push_back(detail::MakeTempSwz(startReg)); lmix.push_back(startReg);
                }
                insertions.push_back({ ls.insertPos, 1, std::move(lmix) });
            }
        }

        for (size_t rp : retPositions) {
            insertions.push_back({ rp, 2, epilogue });
        }

        std::sort(insertions.begin(), insertions.end(), [](const Ins& a, const Ins& b) {
            if (a.pos != b.pos) return a.pos > b.pos;
            return a.order > b.order;
            });

        for (const auto& ins : insertions) {
            toks.insert(toks.begin() + ins.pos, ins.code.begin(), ins.code.end());
        }
        toks[1] = (uint32_t)toks.size();

        uint32_t newShexByteSize = (uint32_t)(toks.size() * 4);
        uint32_t headerBytes = 32u + chunkCount * 4u;
        uint32_t totalOutSize = headerBytes;
        for (uint32_t c = 0; c < chunkCount; ++c) {
            uint32_t origOff = chunkOffsets[c];
            if (origOff + 8 > srcSize) return Fail("Chunk header tasmasi");
            uint32_t origPayloadLen = 0;
            memcpy(&origPayloadLen, src + origOff + 4, 4);
            if ((uint64_t)origOff + 8ULL + origPayloadLen > srcSize) return Fail("Chunk payload tasmasi");
            totalOutSize += 8u + (((int)c == shexIdx) ? newShexByteSize : origPayloadLen);
        }

        outBytes.resize(totalOutSize);
        memcpy(outBytes.data(), src, headerBytes);

        uint32_t writeCursor = headerBytes;
        for (uint32_t c = 0; c < chunkCount; ++c) {
            uint32_t origOff = chunkOffsets[c];
            uint32_t origPayloadLen = 0;
            memcpy(&origPayloadLen, src + origOff + 4, 4);

            memcpy(outBytes.data() + 32 + c * 4, &writeCursor, 4);
            memcpy(outBytes.data() + writeCursor, src + origOff, 4);

            if ((int)c == shexIdx) {
                memcpy(outBytes.data() + writeCursor + 4, &newShexByteSize, 4);
                memcpy(outBytes.data() + writeCursor + 8, toks.data(), newShexByteSize);
                writeCursor += 8u + newShexByteSize;
            }
            else {
                memcpy(outBytes.data() + writeCursor + 4, &origPayloadLen, 4);
                memcpy(outBytes.data() + writeCursor + 8, src + origOff + 8, origPayloadLen);
                writeCursor += 8u + origPayloadLen;
            }
        }

        uint32_t newTotalSize = (uint32_t)outBytes.size();
        memcpy(outBytes.data() + 24, &newTotalSize, 4);

        uint32_t newHash[4] = {};
        ComputeDxbcChecksum(outBytes.data(), outBytes.size(), newHash);
        memcpy(outBytes.data() + 4, newHash, 16);

        if (outInfo) {
            outInfo->oldTemps = oldTemps;
            outInfo->newTemps = effectiveTarget;
            outInfo->captureCount = (uint32_t)captureSites.size();
            outInfo->loopCount = (uint32_t)loopEndSites.size();
        }
        if (errMsg) *errMsg = nullptr;
        return true;
    }

>>>>>>> ff2a906 (test)
} // namespace DxbcPatcher