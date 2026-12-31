/*
 * NVIDIA Image Scaling 1.0.3 for the fullscreen hack upscalers
 *
 * Copyright (c) 2022 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * Copyright 2026 pythonlover02
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and associated documentation files(the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and / or sell copies of
 * the Software, and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions :
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#ifndef NIS_SCALER
#define NIS_SCALER 1
#endif

#define NIS_HDR_MODE_NONE 0
#define NIS_HDR_MODE_PQ 2
#ifndef NIS_HDR_MODE
#define NIS_HDR_MODE NIS_HDR_MODE_NONE
#endif

#ifndef NIS_USE_HALF_PRECISION
#define NIS_USE_HALF_PRECISION 0
#endif

#define NVF float
#define NVF2 vec2
#define NVF3 vec3
#define NVF4 vec4
#define NVI int
#define NVI2 ivec2
#define NVU uint
#define NVU2 uvec2
#define NVB bool
#if NIS_USE_HALF_PRECISION
#define NVH float16_t
#define NVH2 f16vec2
#define NVH3 f16vec3
#define NVH4 f16vec4
#else
#define NVH NVF
#define NVH2 NVF2
#define NVH3 NVF3
#define NVH4 NVF4
#endif
#define NVSHARED shared
#define saturate(x) clamp(x, 0, 1)
#define lerp(a, b, x) mix(a, b, x)
#define GroupMemoryBarrierWithGroupSync() groupMemoryBarrier(); barrier()

#define NIS_SCALE_INT 1
#define NIS_SCALE_FLOAT NVF(1.f)

#if NIS_SCALER
#ifndef NIS_BLOCK_WIDTH
#define NIS_BLOCK_WIDTH 32
#endif
#ifndef NIS_BLOCK_HEIGHT
#define NIS_BLOCK_HEIGHT 24
#endif
#else
#ifndef NIS_BLOCK_WIDTH
#define NIS_BLOCK_WIDTH 32
#endif
#ifndef NIS_BLOCK_HEIGHT
#define NIS_BLOCK_HEIGHT 32
#endif
#endif
#ifndef NIS_THREAD_GROUP_SIZE
#define NIS_THREAD_GROUP_SIZE 256
#endif

layout(local_size_x = NIS_THREAD_GROUP_SIZE, local_size_y = 1, local_size_z = 1) in;

NVF4 nis_sample(NVF2 coord);
void nis_store(NVI2 pos, NVF4 color);

NVF kDetectRatio;
NVF kDetectThres;
NVF kMinContrastRatio;
NVF kRatioNorm;
NVF kContrastBoost;
NVF kEps;
NVF kSharpStartY;
NVF kSharpScaleY;
NVF kSharpStrengthMin;
NVF kSharpStrengthScale;
NVF kSharpLimitMin;
NVF kSharpLimitScale;
NVF kScaleX;
NVF kScaleY;
NVF kSrcNormX;
NVF kSrcNormY;

void nis_set_config(NVF sharpness, NVF2 scale, NVF2 src_norm)
{
    const NVF sharpen_slider = clamp(sharpness, 0.0f, 1.0f) - 0.5f;
    const NVF MaxScale = (sharpen_slider >= 0.0f) ? 1.25f : 1.75f;
    const NVF MinScale = (sharpen_slider >= 0.0f) ? 1.25f : 1.0f;
    const NVF LimitScale = (sharpen_slider >= 0.0f) ? 1.25f : 1.0f;
#if NIS_HDR_MODE == NIS_HDR_MODE_PQ
    const NVF kMaxContrastRatio = 5.0f;
    const NVF kSharpEndY = 0.55f;
    const NVF kSharpStrengthMax = 2.2f + sharpen_slider * MaxScale * 1.8f;
    const NVF kSharpLimitMax = 0.6f + sharpen_slider * LimitScale * 0.6f;
    kDetectThres = 32.0f / 1024.0f;
    kMinContrastRatio = 1.5f;
    kSharpStartY = 0.35f;
    kSharpStrengthMin = max(0.0f, 0.4f + sharpen_slider * MinScale * 1.1f);
    kSharpLimitMin = max(0.06f, 0.10f + sharpen_slider * LimitScale * 0.28f);
#else
    const NVF kMaxContrastRatio = 10.0f;
    const NVF kSharpEndY = 0.9f;
    const NVF kSharpStrengthMax = 1.6f + sharpen_slider * MaxScale * 1.8f;
    const NVF kSharpLimitMax = 0.5f + sharpen_slider * LimitScale * 0.6f;
    kDetectThres = 64.0f / 1024.0f;
    kMinContrastRatio = 2.0f;
    kSharpStartY = 0.45f;
    kSharpStrengthMin = max(0.0f, 0.4f + sharpen_slider * MinScale * 1.2f);
    kSharpLimitMin = max(0.1f, 0.14f + sharpen_slider * LimitScale * 0.32f);
#endif
    kDetectRatio = 2.0f * 1127.0f / 1024.0f;
    kRatioNorm = 1.0f / (kMaxContrastRatio - kMinContrastRatio);
    kContrastBoost = 1.0f;
    kEps = 1.0f / 255.0f;
    kSharpScaleY = 1.0f / (kSharpEndY - kSharpStartY);
    kSharpStrengthScale = kSharpStrengthMax - kSharpStrengthMin;
    kSharpLimitScale = kSharpLimitMax - kSharpLimitMin;
    kScaleX = scale.x;
    kScaleY = scale.y;
    kSrcNormX = src_norm.x;
    kSrcNormY = src_norm.y;
}

NVF getY(NVF3 rgba)
{
#if NIS_HDR_MODE == NIS_HDR_MODE_PQ
    return NVF(0.262f) * rgba.x + NVF(0.678f) * rgba.y + NVF(0.0593f) * rgba.z;
#else
    return NVF(0.2126f) * rgba.x + NVF(0.7152f) * rgba.y + NVF(0.0722f) * rgba.z;
#endif
}

#if NIS_SCALER
NVF4 GetEdgeMap(NVF p[4][4], NVI i, NVI j)
#else
NVF4 GetEdgeMap(NVF p[5][5], NVI i, NVI j)
#endif
{
    const NVF g_0 = abs(p[0 + i][0 + j] + p[0 + i][1 + j] + p[0 + i][2 + j] - p[2 + i][0 + j] - p[2 + i][1 + j] - p[2 + i][2 + j]);
    const NVF g_45 = abs(p[1 + i][0 + j] + p[0 + i][0 + j] + p[0 + i][1 + j] - p[2 + i][1 + j] - p[2 + i][2 + j] - p[1 + i][2 + j]);
    const NVF g_90 = abs(p[0 + i][0 + j] + p[1 + i][0 + j] + p[2 + i][0 + j] - p[0 + i][2 + j] - p[1 + i][2 + j] - p[2 + i][2 + j]);
    const NVF g_135 = abs(p[1 + i][0 + j] + p[2 + i][0 + j] + p[2 + i][1 + j] - p[0 + i][1 + j] - p[0 + i][2 + j] - p[1 + i][2 + j]);

    const NVF g_0_90_max = max(g_0, g_90);
    const NVF g_0_90_min = min(g_0, g_90);
    const NVF g_45_135_max = max(g_45, g_135);
    const NVF g_45_135_min = min(g_45, g_135);

    NVF e_0_90 = 0;
    NVF e_45_135 = 0;

    if (g_0_90_max + g_45_135_max == 0)
    {
        return NVF4(0, 0, 0, 0);
    }

    e_0_90 = min(g_0_90_max / (g_0_90_max + g_45_135_max), 1.0f);
    e_45_135 = 1.0f - e_0_90;

    NVB c_0_90 = (g_0_90_max > (g_0_90_min * kDetectRatio)) && (g_0_90_max > kDetectThres) && (g_0_90_max > g_45_135_min);
    NVB c_45_135 = (g_45_135_max > (g_45_135_min * kDetectRatio)) && (g_45_135_max > kDetectThres) && (g_45_135_max > g_0_90_min);
    NVB c_g_0_90 = g_0_90_max == g_0;
    NVB c_g_45_135 = g_45_135_max == g_45;

    NVF f_e_0_90 = (c_0_90 && c_45_135) ? e_0_90 : 1.0f;
    NVF f_e_45_135 = (c_0_90 && c_45_135) ? e_45_135 : 1.0f;

    NVF weight_0 = (c_0_90 && c_g_0_90) ? f_e_0_90 : 0.0f;
    NVF weight_90 = (c_0_90 && !c_g_0_90) ? f_e_0_90 : 0.0f;
    NVF weight_45 = (c_45_135 && c_g_45_135) ? f_e_45_135 : 0.0f;
    NVF weight_135 = (c_45_135 && !c_g_45_135) ? f_e_45_135 : 0.0f;

    return NVF4(weight_0, weight_90, weight_45, weight_135);
}

#if NIS_SCALER

#define kPhaseCount  64
#define kFilterSize  6
#define kSupportSize 6
#define kPadSize     kSupportSize
#define kTilePitch              (NIS_BLOCK_WIDTH + kPadSize)
#define kTileSize               (kTilePitch * (NIS_BLOCK_HEIGHT + kPadSize))
#define kEdgeMapPitch           (NIS_BLOCK_WIDTH + 2)
#define kEdgeMapSize            (kEdgeMapPitch * (NIS_BLOCK_HEIGHT + 2))

const NVF nis_coef_scale[kPhaseCount * kFilterSize] = NVF[](
    0.0, 0.0, 1.0000, 0.0, 0.0, 0.0,
    0.0029, -0.0127, 1.0000, 0.0132, -0.0034, 0.0,
    0.0063, -0.0249, 0.9985, 0.0269, -0.0068, 0.0,
    0.0088, -0.0361, 0.9956, 0.0415, -0.0103, 0.0005,
    0.0117, -0.0474, 0.9932, 0.0562, -0.0142, 0.0005,
    0.0142, -0.0576, 0.9897, 0.0713, -0.0181, 0.0005,
    0.0166, -0.0674, 0.9844, 0.0874, -0.0220, 0.0010,
    0.0186, -0.0762, 0.9785, 0.1040, -0.0264, 0.0015,
    0.0205, -0.0850, 0.9727, 0.1206, -0.0308, 0.0020,
    0.0225, -0.0928, 0.9648, 0.1382, -0.0352, 0.0024,
    0.0239, -0.1006, 0.9575, 0.1558, -0.0396, 0.0029,
    0.0254, -0.1074, 0.9487, 0.1738, -0.0439, 0.0034,
    0.0264, -0.1138, 0.9390, 0.1929, -0.0488, 0.0044,
    0.0278, -0.1191, 0.9282, 0.2119, -0.0537, 0.0049,
    0.0288, -0.1245, 0.9170, 0.2310, -0.0581, 0.0059,
    0.0293, -0.1294, 0.9058, 0.2510, -0.0630, 0.0063,
    0.0303, -0.1333, 0.8926, 0.2710, -0.0679, 0.0073,
    0.0308, -0.1367, 0.8789, 0.2915, -0.0728, 0.0083,
    0.0308, -0.1401, 0.8657, 0.3120, -0.0776, 0.0093,
    0.0313, -0.1426, 0.8506, 0.3330, -0.0825, 0.0103,
    0.0313, -0.1445, 0.8354, 0.3540, -0.0874, 0.0112,
    0.0313, -0.1460, 0.8193, 0.3755, -0.0923, 0.0122,
    0.0313, -0.1470, 0.8022, 0.3965, -0.0967, 0.0137,
    0.0308, -0.1479, 0.7856, 0.4185, -0.1016, 0.0146,
    0.0303, -0.1479, 0.7681, 0.4399, -0.1060, 0.0156,
    0.0298, -0.1479, 0.7505, 0.4614, -0.1104, 0.0166,
    0.0293, -0.1470, 0.7314, 0.4829, -0.1147, 0.0181,
    0.0288, -0.1460, 0.7119, 0.5049, -0.1187, 0.0190,
    0.0278, -0.1445, 0.6929, 0.5264, -0.1226, 0.0200,
    0.0273, -0.1431, 0.6724, 0.5479, -0.1260, 0.0215,
    0.0264, -0.1411, 0.6528, 0.5693, -0.1299, 0.0225,
    0.0254, -0.1387, 0.6323, 0.5903, -0.1328, 0.0234,
    0.0244, -0.1357, 0.6113, 0.6113, -0.1357, 0.0244,
    0.0234, -0.1328, 0.5903, 0.6323, -0.1387, 0.0254,
    0.0225, -0.1299, 0.5693, 0.6528, -0.1411, 0.0264,
    0.0215, -0.1260, 0.5479, 0.6724, -0.1431, 0.0273,
    0.0200, -0.1226, 0.5264, 0.6929, -0.1445, 0.0278,
    0.0190, -0.1187, 0.5049, 0.7119, -0.1460, 0.0288,
    0.0181, -0.1147, 0.4829, 0.7314, -0.1470, 0.0293,
    0.0166, -0.1104, 0.4614, 0.7505, -0.1479, 0.0298,
    0.0156, -0.1060, 0.4399, 0.7681, -0.1479, 0.0303,
    0.0146, -0.1016, 0.4185, 0.7856, -0.1479, 0.0308,
    0.0137, -0.0967, 0.3965, 0.8022, -0.1470, 0.0313,
    0.0122, -0.0923, 0.3755, 0.8193, -0.1460, 0.0313,
    0.0112, -0.0874, 0.3540, 0.8354, -0.1445, 0.0313,
    0.0103, -0.0825, 0.3330, 0.8506, -0.1426, 0.0313,
    0.0093, -0.0776, 0.3120, 0.8657, -0.1401, 0.0308,
    0.0083, -0.0728, 0.2915, 0.8789, -0.1367, 0.0308,
    0.0073, -0.0679, 0.2710, 0.8926, -0.1333, 0.0303,
    0.0063, -0.0630, 0.2510, 0.9058, -0.1294, 0.0293,
    0.0059, -0.0581, 0.2310, 0.9170, -0.1245, 0.0288,
    0.0049, -0.0537, 0.2119, 0.9282, -0.1191, 0.0278,
    0.0044, -0.0488, 0.1929, 0.9390, -0.1138, 0.0264,
    0.0034, -0.0439, 0.1738, 0.9487, -0.1074, 0.0254,
    0.0029, -0.0396, 0.1558, 0.9575, -0.1006, 0.0239,
    0.0024, -0.0352, 0.1382, 0.9648, -0.0928, 0.0225,
    0.0020, -0.0308, 0.1206, 0.9727, -0.0850, 0.0205,
    0.0015, -0.0264, 0.1040, 0.9785, -0.0762, 0.0186,
    0.0010, -0.0220, 0.0874, 0.9844, -0.0674, 0.0166,
    0.0005, -0.0181, 0.0713, 0.9897, -0.0576, 0.0142,
    0.0005, -0.0142, 0.0562, 0.9932, -0.0474, 0.0117,
    0.0005, -0.0103, 0.0415, 0.9956, -0.0361, 0.0088,
    0.0, -0.0068, 0.0269, 0.9985, -0.0249, 0.0063,
    0.0, -0.0034, 0.0132, 1.0000, -0.0127, 0.0029
);

const NVF nis_coef_usm[kPhaseCount * kFilterSize] = NVF[](
    0.0, -0.6001, 1.2002, -0.6001, 0.0, 0.0,
    0.0029, -0.6084, 1.1987, -0.5903, -0.0029, 0.0,
    0.0049, -0.6147, 1.1958, -0.5791, -0.0068, 0.0005,
    0.0073, -0.6196, 1.1890, -0.5659, -0.0103, 0.0,
    0.0093, -0.6235, 1.1802, -0.5513, -0.0151, 0.0,
    0.0112, -0.6265, 1.1699, -0.5352, -0.0195, 0.0005,
    0.0122, -0.6270, 1.1582, -0.5181, -0.0259, 0.0005,
    0.0142, -0.6284, 1.1455, -0.5005, -0.0317, 0.0005,
    0.0156, -0.6265, 1.1274, -0.4790, -0.0386, 0.0005,
    0.0166, -0.6235, 1.1089, -0.4570, -0.0454, 0.0010,
    0.0176, -0.6187, 1.0879, -0.4346, -0.0532, 0.0010,
    0.0181, -0.6138, 1.0659, -0.4102, -0.0615, 0.0015,
    0.0190, -0.6069, 1.0405, -0.3843, -0.0698, 0.0015,
    0.0195, -0.6006, 1.0161, -0.3574, -0.0796, 0.0020,
    0.0200, -0.5928, 0.9893, -0.3286, -0.0898, 0.0024,
    0.0200, -0.5820, 0.9580, -0.2988, -0.1001, 0.0029,
    0.0200, -0.5728, 0.9292, -0.2690, -0.1104, 0.0034,
    0.0200, -0.5620, 0.8975, -0.2368, -0.1226, 0.0039,
    0.0205, -0.5498, 0.8643, -0.2046, -0.1343, 0.0044,
    0.0200, -0.5371, 0.8301, -0.1709, -0.1465, 0.0049,
    0.0195, -0.5239, 0.7944, -0.1367, -0.1587, 0.0054,
    0.0195, -0.5107, 0.7598, -0.1021, -0.1724, 0.0059,
    0.0190, -0.4966, 0.7231, -0.0649, -0.1865, 0.0063,
    0.0186, -0.4819, 0.6846, -0.0288, -0.1997, 0.0068,
    0.0186, -0.4668, 0.6460, 0.0093, -0.2144, 0.0073,
    0.0176, -0.4507, 0.6055, 0.0479, -0.2290, 0.0083,
    0.0171, -0.4370, 0.5693, 0.0859, -0.2446, 0.0088,
    0.0161, -0.4199, 0.5283, 0.1255, -0.2598, 0.0098,
    0.0161, -0.4048, 0.4883, 0.1655, -0.2754, 0.0103,
    0.0151, -0.3887, 0.4497, 0.2041, -0.2910, 0.0107,
    0.0142, -0.3711, 0.4072, 0.2446, -0.3066, 0.0117,
    0.0137, -0.3555, 0.3672, 0.2852, -0.3228, 0.0122,
    0.0132, -0.3394, 0.3262, 0.3262, -0.3394, 0.0132,
    0.0122, -0.3228, 0.2852, 0.3672, -0.3555, 0.0137,
    0.0117, -0.3066, 0.2446, 0.4072, -0.3711, 0.0142,
    0.0107, -0.2910, 0.2041, 0.4497, -0.3887, 0.0151,
    0.0103, -0.2754, 0.1655, 0.4883, -0.4048, 0.0161,
    0.0098, -0.2598, 0.1255, 0.5283, -0.4199, 0.0161,
    0.0088, -0.2446, 0.0859, 0.5693, -0.4370, 0.0171,
    0.0083, -0.2290, 0.0479, 0.6055, -0.4507, 0.0176,
    0.0073, -0.2144, 0.0093, 0.6460, -0.4668, 0.0186,
    0.0068, -0.1997, -0.0288, 0.6846, -0.4819, 0.0186,
    0.0063, -0.1865, -0.0649, 0.7231, -0.4966, 0.0190,
    0.0059, -0.1724, -0.1021, 0.7598, -0.5107, 0.0195,
    0.0054, -0.1587, -0.1367, 0.7944, -0.5239, 0.0195,
    0.0049, -0.1465, -0.1709, 0.8301, -0.5371, 0.0200,
    0.0044, -0.1343, -0.2046, 0.8643, -0.5498, 0.0205,
    0.0039, -0.1226, -0.2368, 0.8975, -0.5620, 0.0200,
    0.0034, -0.1104, -0.2690, 0.9292, -0.5728, 0.0200,
    0.0029, -0.1001, -0.2988, 0.9580, -0.5820, 0.0200,
    0.0024, -0.0898, -0.3286, 0.9893, -0.5928, 0.0200,
    0.0020, -0.0796, -0.3574, 1.0161, -0.6006, 0.0195,
    0.0015, -0.0698, -0.3843, 1.0405, -0.6069, 0.0190,
    0.0015, -0.0615, -0.4102, 1.0659, -0.6138, 0.0181,
    0.0010, -0.0532, -0.4346, 1.0879, -0.6187, 0.0176,
    0.0010, -0.0454, -0.4570, 1.1089, -0.6235, 0.0166,
    0.0005, -0.0386, -0.4790, 1.1274, -0.6265, 0.0156,
    0.0005, -0.0317, -0.5005, 1.1455, -0.6284, 0.0142,
    0.0005, -0.0259, -0.5181, 1.1582, -0.6270, 0.0122,
    0.0005, -0.0195, -0.5352, 1.1699, -0.6265, 0.0112,
    0.0, -0.0151, -0.5513, 1.1802, -0.6235, 0.0093,
    0.0, -0.0103, -0.5659, 1.1890, -0.6196, 0.0073,
    0.0005, -0.0068, -0.5791, 1.1958, -0.6147, 0.0049,
    0.0, -0.0029, -0.5903, 1.1987, -0.6084, 0.0029
);

NVSHARED NVF shPixelsY[kTileSize];
NVSHARED NVH shCoefScaler[kPhaseCount][kFilterSize];
NVSHARED NVH shCoefUSM[kPhaseCount][kFilterSize];
NVSHARED NVH4 shEdgeMap[kEdgeMapSize];

void LoadFilterBanksSh(NVI i0)
{
    for (NVI i = i0; i < kPhaseCount * kFilterSize; i += NIS_THREAD_GROUP_SIZE)
    {
        NVI phase = i / kFilterSize;
        NVI tap = i % kFilterSize;

        shCoefScaler[phase][tap] = NVH(nis_coef_scale[i]);
        shCoefUSM[phase][tap] = NVH(nis_coef_usm[i]);
    }
}

NVF CalcLTI(NVF p0, NVF p1, NVF p2, NVF p3, NVF p4, NVF p5, NVI phase_index)
{
    const NVB selector = (phase_index <= kPhaseCount / 2);
    NVF sel = selector ? p0 : p3;
    const NVF a_min = min(min(p1, p2), sel);
    const NVF a_max = max(max(p1, p2), sel);
    sel = selector ? p2 : p5;
    const NVF b_min = min(min(p3, p4), sel);
    const NVF b_max = max(max(p3, p4), sel);

    const NVF a_cont = a_max - a_min;
    const NVF b_cont = b_max - b_min;

    const NVF cont_ratio = max(a_cont, b_cont) / (min(a_cont, b_cont) + kEps);
    return (1.0f - saturate((cont_ratio - kMinContrastRatio) * kRatioNorm)) * kContrastBoost;
}

NVF4 GetInterpEdgeMap(const NVF4 edge[2][2], NVF phase_frac_x, NVF phase_frac_y)
{
    NVF4 h0 = lerp(edge[0][0], edge[0][1], phase_frac_x);
    NVF4 h1 = lerp(edge[1][0], edge[1][1], phase_frac_x);
    return lerp(h0, h1, phase_frac_y);
}

NVF EvalPoly6(const NVF pxl[6], NVI phase_int)
{
    NVF y = 0.f;
    for (NVI i = 0; i < 6; ++i)
    {
        y += shCoefScaler[phase_int][i] * pxl[i];
    }
    NVF y_usm = 0.f;
    for (NVI i = 0; i < 6; ++i)
    {
        y_usm += shCoefUSM[phase_int][i] * pxl[i];
    }

    const NVF y_scale = 1.0f - saturate((y * (1.0f / NIS_SCALE_FLOAT) - kSharpStartY) * kSharpScaleY);
    const NVF y_sharpness = y_scale * kSharpStrengthScale + kSharpStrengthMin;

    y_usm *= y_sharpness;

    const NVF y_sharpness_limit = (y_scale * kSharpLimitScale + kSharpLimitMin) * y;

    y_usm = min(y_sharpness_limit, max(-y_sharpness_limit, y_usm));
    y_usm *= CalcLTI(pxl[0], pxl[1], pxl[2], pxl[3], pxl[4], pxl[5], phase_int);

    return y + y_usm;
}

NVF FilterNormal(const NVF p[6][6], NVI phase_x_frac_int, NVI phase_y_frac_int)
{
    NVF h_acc = 0.0f;
    for (NVI j = 0; j < 6; ++j)
    {
        NVF v_acc = 0.0f;
        for (NVI i = 0; i < 6; ++i)
        {
            v_acc += p[i][j] * shCoefScaler[phase_y_frac_int][i];
        }
        h_acc += v_acc * shCoefScaler[phase_x_frac_int][j];
    }

    return h_acc;
}

NVF AddDirFilters(NVF p[6][6], NVF phase_x_frac, NVF phase_y_frac, NVI phase_x_frac_int, NVI phase_y_frac_int, NVF4 w)
{
    NVF f = 0;
    if (w.x > 0.0f)
    {
        NVF interp0Deg[6];
        for (NVI i = 0; i < 6; ++i)
        {
            interp0Deg[i] = lerp(p[i][2], p[i][3], phase_x_frac);
        }
        f += EvalPoly6(interp0Deg, phase_y_frac_int) * w.x;
    }
    if (w.y > 0.0f)
    {
        NVF interp90Deg[6];
        for (NVI i = 0; i < 6; ++i)
        {
            interp90Deg[i] = lerp(p[2][i], p[3][i], phase_y_frac);
        }
        f += EvalPoly6(interp90Deg, phase_x_frac_int) * w.y;
    }
    if (w.z > 0.0f)
    {
        NVF pphase_b45 = 0.5f + 0.5f * (phase_x_frac - phase_y_frac);

        NVF temp_interp45Deg[7];
        temp_interp45Deg[1] = lerp(p[2][1], p[1][2], pphase_b45);
        temp_interp45Deg[3] = lerp(p[3][2], p[2][3], pphase_b45);
        temp_interp45Deg[5] = lerp(p[4][3], p[3][4], pphase_b45);
        {
            pphase_b45 = pphase_b45 - 0.5f;
            NVF a = (pphase_b45 >= 0.f) ? p[0][2] : p[2][0];
            NVF b = (pphase_b45 >= 0.f) ? p[1][3] : p[3][1];
            NVF c = (pphase_b45 >= 0.f) ? p[2][4] : p[4][2];
            NVF d = (pphase_b45 >= 0.f) ? p[3][5] : p[5][3];
            temp_interp45Deg[0] = lerp(p[1][1], a, abs(pphase_b45));
            temp_interp45Deg[2] = lerp(p[2][2], b, abs(pphase_b45));
            temp_interp45Deg[4] = lerp(p[3][3], c, abs(pphase_b45));
            temp_interp45Deg[6] = lerp(p[4][4], d, abs(pphase_b45));
        }

        NVF interp45Deg[6];
        NVF pphase_p45 = phase_x_frac + phase_y_frac;
        if (pphase_p45 >= 1)
        {
            for (NVI i = 0; i < 6; i++)
            {
                interp45Deg[i] = temp_interp45Deg[i + 1];
            }
            pphase_p45 = pphase_p45 - 1;
        }
        else
        {
            for (NVI i = 0; i < 6; i++)
            {
                interp45Deg[i] = temp_interp45Deg[i];
            }
        }

        f += EvalPoly6(interp45Deg, NVI(pphase_p45 * 64)) * w.z;
    }
    if (w.w > 0.0f)
    {
        NVF pphase_b135 = 0.5f * (phase_x_frac + phase_y_frac);

        NVF temp_interp135Deg[7];
        temp_interp135Deg[1] = lerp(p[3][1], p[4][2], pphase_b135);
        temp_interp135Deg[3] = lerp(p[2][2], p[3][3], pphase_b135);
        temp_interp135Deg[5] = lerp(p[1][3], p[2][4], pphase_b135);
        {
            pphase_b135 = pphase_b135 - 0.5f;
            NVF a = (pphase_b135 >= 0.f) ? p[5][2] : p[3][0];
            NVF b = (pphase_b135 >= 0.f) ? p[4][3] : p[2][1];
            NVF c = (pphase_b135 >= 0.f) ? p[3][4] : p[1][2];
            NVF d = (pphase_b135 >= 0.f) ? p[2][5] : p[0][3];
            temp_interp135Deg[0] = lerp(p[4][1], a, abs(pphase_b135));
            temp_interp135Deg[2] = lerp(p[3][2], b, abs(pphase_b135));
            temp_interp135Deg[4] = lerp(p[2][3], c, abs(pphase_b135));
            temp_interp135Deg[6] = lerp(p[1][4], d, abs(pphase_b135));
        }

        NVF interp135Deg[6];
        NVF pphase_p135 = 1 + (phase_x_frac - phase_y_frac);
        if (pphase_p135 >= 1)
        {
            for (NVI i = 0; i < 6; ++i)
            {
                interp135Deg[i] = temp_interp135Deg[i + 1];
            }
            pphase_p135 = pphase_p135 - 1;
        }
        else
        {
            for (NVI i = 0; i < 6; ++i)
            {
                interp135Deg[i] = temp_interp135Deg[i];
            }
        }

        f += EvalPoly6(interp135Deg, NVI(pphase_p135 * 64)) * w.w;
    }
    return f;
}

void NVScaler(NVU2 blockIdx, NVU threadIdx)
{
    NVI dstBlockX = NVI(NIS_BLOCK_WIDTH * blockIdx.x);
    NVI dstBlockY = NVI(NIS_BLOCK_HEIGHT * blockIdx.y);

    const NVI srcBlockStartX = NVI(floor((dstBlockX + 0.5f) * kScaleX - 0.5f));
    const NVI srcBlockStartY = NVI(floor((dstBlockY + 0.5f) * kScaleY - 0.5f));
    const NVI srcBlockEndX = NVI(ceil((dstBlockX + NIS_BLOCK_WIDTH + 0.5f) * kScaleX - 0.5f));
    const NVI srcBlockEndY = NVI(ceil((dstBlockY + NIS_BLOCK_HEIGHT + 0.5f) * kScaleY - 0.5f));

    NVI numTilePixelsX = srcBlockEndX - srcBlockStartX + kSupportSize - 1;
    NVI numTilePixelsY = srcBlockEndY - srcBlockStartY + kSupportSize - 1;

    numTilePixelsX += numTilePixelsX & 0x1;
    numTilePixelsY += numTilePixelsY & 0x1;
    const NVI numTilePixels = numTilePixelsX * numTilePixelsY;

    const NVI numEdgeMapPixelsX = numTilePixelsX - kSupportSize + 2;
    const NVI numEdgeMapPixelsY = numTilePixelsY - kSupportSize + 2;
    const NVI numEdgeMapPixels = numEdgeMapPixelsX * numEdgeMapPixelsY;

    {
        for (NVU i = threadIdx * 2; i < NVU(numTilePixels) >> 1; i += NIS_THREAD_GROUP_SIZE * 2)
        {
            NVU py = (i / numTilePixelsX) * 2;
            NVU px = i % numTilePixelsX;

            NVF kShift = 0.5f - (kSupportSize - 1) / 2;
            const NVF tx = (srcBlockStartX + px + kShift) * kSrcNormX;
            const NVF ty = (srcBlockStartY + py + kShift) * kSrcNormY;
            NVF p[2][2];
            for (NVI j = 0; j < 2; j++)
            {
                for (NVI k = 0; k < 2; k++)
                {
                    const NVF4 px = nis_sample(NVF2(tx + k * kSrcNormX, ty + j * kSrcNormY));
                    p[j][k] = getY(px.xyz);
                }
            }
            const NVU idx = py * kTilePitch + px;
            shPixelsY[idx] = NVH(p[0][0]);
            shPixelsY[idx + 1] = NVH(p[0][1]);
            shPixelsY[idx + kTilePitch] = NVH(p[1][0]);
            shPixelsY[idx + kTilePitch + 1] = NVH(p[1][1]);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    {
        for (NVU i = threadIdx * 2; i < NVU(numEdgeMapPixels) >> 1; i += NIS_THREAD_GROUP_SIZE * 2)
        {
            NVU py = (i / numEdgeMapPixelsX) * 2;
            NVU px = i % numEdgeMapPixelsX;

            const NVU edgeMapIdx = py * kEdgeMapPitch + px;

            NVU tileCornerIdx = (py + 1) * kTilePitch + px + 1;
            NVF p[4][4];
            for (NVI j = 0; j < 4; j++)
            {
                for (NVI k = 0; k < 4; k++)
                {
                    p[j][k] = shPixelsY[tileCornerIdx + j * kTilePitch + k];
                }
            }

            shEdgeMap[edgeMapIdx] = NVH4(GetEdgeMap(p, 0, 0));
            shEdgeMap[edgeMapIdx + 1] = NVH4(GetEdgeMap(p, 0, 1));
            shEdgeMap[edgeMapIdx + kEdgeMapPitch] = NVH4(GetEdgeMap(p, 1, 0));
            shEdgeMap[edgeMapIdx + kEdgeMapPitch + 1] = NVH4(GetEdgeMap(p, 1, 1));
        }
    }
    LoadFilterBanksSh(NVI(threadIdx));
    GroupMemoryBarrierWithGroupSync();

    const NVI2 pos = NVI2(NVU(threadIdx) % NVU(NIS_BLOCK_WIDTH), NVU(threadIdx) / NVU(NIS_BLOCK_WIDTH));
    const NVI dstX = dstBlockX + pos.x;
    const NVF srcX = (0.5f + dstX) * kScaleX - 0.5f;
    const NVI px = NVI(floor(srcX) - srcBlockStartX);
    const NVF fx = srcX - floor(srcX);
    const NVI fx_int = NVI(fx * kPhaseCount);

    for (NVI k = 0; k < NIS_BLOCK_WIDTH * NIS_BLOCK_HEIGHT / NIS_THREAD_GROUP_SIZE; ++k)
    {
        const NVI dstY = dstBlockY + pos.y + k * (NIS_THREAD_GROUP_SIZE / NIS_BLOCK_WIDTH);
        const NVF srcY = (0.5f + dstY) * kScaleY - 0.5f;
        {
            const NVI py = NVI(floor(srcY) - srcBlockStartY);
            const NVF fy = srcY - floor(srcY);
            const NVI fy_int = NVI(fy * kPhaseCount);

            const NVI startEdgeMapIdx = py * kEdgeMapPitch + px;
            NVF4 edge[2][2];
            for (NVI i = 0; i < 2; i++)
            {
                for (NVI j = 0; j < 2; j++)
                {
                    edge[i][j] = shEdgeMap[startEdgeMapIdx + (i * kEdgeMapPitch) + j];
                }
            }
            const NVF4 w = GetInterpEdgeMap(edge, fx, fy) * NIS_SCALE_INT;

            const NVI startTileIdx = py * kTilePitch + px;
            NVF p[6][6];
            {
                for (NVI i = 0; i < 6; ++i)
                {
                    for (NVI j = 0; j < 6; ++j)
                    {
                        p[i][j] = shPixelsY[startTileIdx + i * kTilePitch + j];
                    }
                }
            }

            const NVF baseWeight = NIS_SCALE_FLOAT - w.x - w.y - w.z - w.w;

            NVF opY = 0;

            opY += FilterNormal(p, fx_int, fy_int) * baseWeight;

            opY += AddDirFilters(p, fx, fy, fx_int, fy_int, w);

            NVF2 coord = NVF2((srcX + 0.5f) * kSrcNormX, (srcY + 0.5f) * kSrcNormY);
            NVF2 dstCoord = NVF2(dstX, dstY);

            NVF4 op = nis_sample(coord);
            NVF y = getY(NVF3(op.x, op.y, op.z));

            const NVF corr = opY * (1.0f / NIS_SCALE_FLOAT) - y;
            op.x += corr;
            op.y += corr;
            op.z += corr;

            nis_store(NVI2(dstCoord), op);
        }
    }
}
#else

#define kSupportSize 5
#define kNumPixelsX  (NIS_BLOCK_WIDTH + kSupportSize + 1)
#define kNumPixelsY  (NIS_BLOCK_HEIGHT + kSupportSize + 1)

NVSHARED NVF shPixelsY[kNumPixelsY][kNumPixelsX];

NVF CalcLTIFast(const NVF y[5])
{
    const NVF a_min = min(min(y[0], y[1]), y[2]);
    const NVF a_max = max(max(y[0], y[1]), y[2]);

    const NVF b_min = min(min(y[2], y[3]), y[4]);
    const NVF b_max = max(max(y[2], y[3]), y[4]);

    const NVF a_cont = a_max - a_min;
    const NVF b_cont = b_max - b_min;

    const NVF cont_ratio = max(a_cont, b_cont) / (min(a_cont, b_cont) + kEps);
    return (1.0f - saturate((cont_ratio - kMinContrastRatio) * kRatioNorm)) * kContrastBoost;
}

NVF EvalUSM(const NVF pxl[5], const NVF sharpnessStrength, const NVF sharpnessLimit)
{
    NVF y_usm = -0.6001f * pxl[1] + 1.2002f * pxl[2] - 0.6001f * pxl[3];
    y_usm *= sharpnessStrength;
    y_usm = min(sharpnessLimit, max(-sharpnessLimit, y_usm));
    y_usm *= CalcLTIFast(pxl);

    return y_usm;
}

NVF4 GetDirUSM(const NVF p[5][5])
{
    const NVF scaleY = 1.0f - saturate((p[2][2] - kSharpStartY) * kSharpScaleY);
    const NVF sharpnessStrength = scaleY * kSharpStrengthScale + kSharpStrengthMin;
    const NVF sharpnessLimit = (scaleY * kSharpLimitScale + kSharpLimitMin) * p[2][2];

    NVF4 rval;
    NVF interp0Deg[5];
    {
        for (NVI i = 0; i < 5; ++i)
        {
            interp0Deg[i] = p[i][2];
        }
    }

    rval.x = EvalUSM(interp0Deg, sharpnessStrength, sharpnessLimit);

    NVF interp90Deg[5];
    {
        for (NVI i = 0; i < 5; ++i)
        {
            interp90Deg[i] = p[2][i];
        }
    }

    rval.y = EvalUSM(interp90Deg, sharpnessStrength, sharpnessLimit);

    NVF interp45Deg[5];
    interp45Deg[0] = p[1][1];
    interp45Deg[1] = lerp(p[2][1], p[1][2], 0.5f);
    interp45Deg[2] = p[2][2];
    interp45Deg[3] = lerp(p[3][2], p[2][3], 0.5f);
    interp45Deg[4] = p[3][3];

    rval.z = EvalUSM(interp45Deg, sharpnessStrength, sharpnessLimit);

    NVF interp135Deg[5];
    interp135Deg[0] = p[3][1];
    interp135Deg[1] = lerp(p[3][2], p[2][1], 0.5f);
    interp135Deg[2] = p[2][2];
    interp135Deg[3] = lerp(p[2][3], p[1][2], 0.5f);
    interp135Deg[4] = p[1][3];

    rval.w = EvalUSM(interp135Deg, sharpnessStrength, sharpnessLimit);
    return rval;
}

void NVSharpen(NVU2 blockIdx, NVU threadIdx)
{
    const NVI dstBlockX = NVI(NIS_BLOCK_WIDTH * blockIdx.x);
    const NVI dstBlockY = NVI(NIS_BLOCK_HEIGHT * blockIdx.y);

    const NVF kShift = 0.5f - kSupportSize / 2;

    for (NVI i = NVI(threadIdx) * 2; i < kNumPixelsX * kNumPixelsY / 2; i += NIS_THREAD_GROUP_SIZE * 2)
    {
        NVU2 pos = NVU2(NVU(i) % NVU(kNumPixelsX), NVU(i) / NVU(kNumPixelsX) * 2);
        for (NVI dy = 0; dy < 2; dy++)
        {
            for (NVI dx = 0; dx < 2; dx++)
            {
                const NVF tx = (dstBlockX + pos.x + dx + kShift) * kSrcNormX;
                const NVF ty = (dstBlockY + pos.y + dy + kShift) * kSrcNormY;
                const NVF4 px = nis_sample(NVF2(tx, ty));
                shPixelsY[pos.y + dy][pos.x + dx] = getY(px.xyz);
            }
        }
    }

    GroupMemoryBarrierWithGroupSync();

    for (NVI k = NVI(threadIdx); k < NIS_BLOCK_WIDTH * NIS_BLOCK_HEIGHT; k += NIS_THREAD_GROUP_SIZE)
    {
        const NVI2 pos = NVI2(NVU(k) % NVU(NIS_BLOCK_WIDTH), NVU(k) / NVU(NIS_BLOCK_WIDTH));

        NVF p[5][5];
        for (NVI i = 0; i < 5; ++i)
        {
            for (NVI j = 0; j < 5; ++j)
            {
                p[i][j] = shPixelsY[pos.y + i][pos.x + j];
            }
        }

        NVF4 dirUSM = GetDirUSM(p);

        NVF4 w = GetEdgeMap(p, kSupportSize / 2 - 1, kSupportSize / 2 - 1);

        const NVF usmY = (dirUSM.x * w.x + dirUSM.y * w.y + dirUSM.z * w.z + dirUSM.w * w.w);

        const NVI dstX = dstBlockX + pos.x;
        const NVI dstY = dstBlockY + pos.y;

        NVF2 coord = NVF2((dstX + 0.5f) * kSrcNormX, (dstY + 0.5f) * kSrcNormY);
        NVF2 dstCoord = NVF2(dstX, dstY);
        {
            NVF4 op = nis_sample(coord);
            op.x += usmY;
            op.y += usmY;
            op.z += usmY;
            nis_store(NVI2(dstCoord), op);
        }
    }
}
#endif

void nis(NVU2 block, NVU thread)
{
#if NIS_SCALER
    NVScaler(block, thread);
#else
    NVSharpen(block, thread);
#endif
}
