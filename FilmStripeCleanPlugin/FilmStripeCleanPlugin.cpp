#include "FilmStripeCleanPlugin.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "ofxsImageEffect.h"
#include "ofxsMultiThread.h"
#include "ofxsProcessing.h"

#define kPluginName "Film Stripe Clean"
#define kPluginGrouping "IMH Group Plugins/Film/Restore"
#define kPluginDescription \
    "IMH Group Plugins. Reduces vertical banding and column-wise exposure stripes often seen on scanned film by " \
    "estimating a smooth horizontal profile of column luminance and applying a gentle per-column correction. " \
    "Optional edge protection, margin masking, factor smoothing, thin-line reduction, output mix, " \
    "temporal smoothing of the column profile (neighbour frames), chroma protection, cast presets, " \
    "and optional 3D .cube LUT (including DOMAIN_MIN/MAX when present)."
#define kPluginIdentifier "com.imhgroup.filmstripeclean"
#define kPluginVersionMajor 1
#define kPluginVersionMinor 7

#define kSupportsTiles false
#define kSupportsMultiResolution false
#define kSupportsMultipleClipPARs false

namespace {

inline float luma709(float r, float g, float b)
{
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

inline float clampf(float v, float lo, float hi)
{
    return std::min(hi, std::max(lo, v));
}

float medianFloats(float* v, int n)
{
    if (n <= 0)
    {
        return 0.f;
    }
    for (int i = 1; i < n; ++i)
    {
        const float key = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > key)
        {
            v[j + 1] = v[j];
            --j;
        }
        v[j + 1] = key;
    }
    if ((n & 1) == 1)
    {
        return v[n / 2];
    }
    return 0.5f * (v[n / 2 - 1] + v[n / 2]);
}

void buildColumnMeans(OFX::Image* src, const OfxRectI& b, std::vector<float>& outMean)
{
    const int w = b.x2 - b.x1;
    const int h = b.y2 - b.y1;
    outMean.assign(static_cast<size_t>(w), 0.f);
    if (w <= 0 || h <= 0)
    {
        return;
    }

    for (int xi = 0; xi < w; ++xi)
    {
        const int x = b.x1 + xi;
        double acc = 0.0;
        int validRows = 0;
        for (int y = b.y1; y < b.y2; ++y)
        {
            const float* p = static_cast<const float*>(src->getPixelAddress(x, y));
            if (p)
            {
                acc += static_cast<double>(luma709(p[0], p[1], p[2]));
                ++validRows;
            }
        }
        outMean[static_cast<size_t>(xi)] =
            validRows > 0 ? static_cast<float>(acc / static_cast<double>(validRows)) : 0.f;
    }
}

void boxSmooth1D(const std::vector<float>& in, int radius, std::vector<float>& out)
{
    const int n = static_cast<int>(in.size());
    out.resize(static_cast<size_t>(n));
    if (n == 0)
    {
        return;
    }
    const int r = std::max(0, radius);
    if (r == 0)
    {
        out = in;
        return;
    }

    std::vector<double> pref(static_cast<size_t>(n) + 1u, 0.0);
    for (int i = 0; i < n; ++i)
    {
        pref[static_cast<size_t>(i + 1)] =
            pref[static_cast<size_t>(i)] + static_cast<double>(in[static_cast<size_t>(i)]);
    }

    for (int i = 0; i < n; ++i)
    {
        const int x0 = std::max(0, i - r);
        const int x1 = std::min(n - 1, i + r);
        const double sum = pref[static_cast<size_t>(x1 + 1)] - pref[static_cast<size_t>(x0)];
        const int cnt = x1 - x0 + 1;
        out[static_cast<size_t>(i)] = static_cast<float>(sum / static_cast<double>(cnt));
    }
}

void buildColumnFactors(const std::vector<float>& colMean,
                        int radius,
                        float strength,
                        float maxStretch,
                        std::vector<float>& factors)
{
    const int n = static_cast<int>(colMean.size());
    factors.resize(static_cast<size_t>(n));
    if (n == 0)
    {
        return;
    }

    std::vector<float> smooth;
    boxSmooth1D(colMean, radius, smooth);

    const float lo = 1.0f / std::max(1.000001f, maxStretch);
    const float hi = std::max(1.000001f, maxStretch);
    const float eps = 1.0e-4f;

    for (int i = 0; i < n; ++i)
    {
        const float m = std::max(colMean[static_cast<size_t>(i)], eps);
        const float s = std::max(smooth[static_cast<size_t>(i)], eps);
        float ratio = s / m;
        ratio = clampf(ratio, lo, hi);
        const float f = 1.f + strength * (ratio - 1.f);
        factors[static_cast<size_t>(i)] = f;
    }
}

bool imageBoundsMatch(const OFX::Image* img, const OfxRectI& br)
{
    if (!img)
    {
        return false;
    }
    const OfxRectI bi = img->getBounds();
    return bi.x1 == br.x1 && bi.x2 == br.x2 && bi.y1 == br.y1 && bi.y2 == br.y2;
}

void buildColumnMeansTemporal(OFX::Image* prev,
                              OFX::Image* curr,
                              OFX::Image* next,
                              const OfxRectI& b,
                              float temporalBlend,
                              std::vector<float>& outMean)
{
    if (!curr)
    {
        return;
    }
    if (temporalBlend <= 1.0e-6f)
    {
        buildColumnMeans(curr, b, outMean);
        return;
    }

    OFX::Image* usePrev = prev ? prev : curr;
    OFX::Image* useNext = next ? next : curr;

    std::vector<float> mPrev, mCurr, mNext;
    buildColumnMeans(curr, b, mCurr);
    if (usePrev == curr && useNext == curr)
    {
        outMean = mCurr;
        return;
    }
    if (usePrev == curr)
    {
        mPrev = mCurr;
    }
    else if (!imageBoundsMatch(usePrev, b))
    {
        mPrev = mCurr;
    }
    else
    {
        buildColumnMeans(usePrev, b, mPrev);
    }
    if (useNext == curr)
    {
        mNext = mCurr;
    }
    else if (!imageBoundsMatch(useNext, b))
    {
        mNext = mCurr;
    }
    else
    {
        buildColumnMeans(useNext, b, mNext);
    }

    const int n = static_cast<int>(mCurr.size());
    outMean.resize(static_cast<size_t>(n));
    const float w = clampf(temporalBlend, 0.f, 1.f);
    const float u = 1.f - w;
    for (int i = 0; i < n; ++i)
    {
        const float avg = (mPrev[static_cast<size_t>(i)] + mCurr[static_cast<size_t>(i)] +
                           mNext[static_cast<size_t>(i)]) *
                          (1.f / 3.f);
        outMean[static_cast<size_t>(i)] = u * mCurr[static_cast<size_t>(i)] + w * avg;
    }
}

void applyMarginNeutral(std::vector<float>& factors, int margin)
{
    const int n = static_cast<int>(factors.size());
    if (n == 0 || margin <= 0)
    {
        return;
    }
    const int m = std::min(margin, n / 2);
    for (int i = 0; i < m; ++i)
    {
        factors[static_cast<size_t>(i)] = 1.f;
        factors[static_cast<size_t>(n - 1 - i)] = 1.f;
    }
}

float columnFactorWithEdgeProtect(const float* srcPix,
                                  const float* leftPix,
                                  const float* rightPix,
                                  float baseFactor,
                                  float edgeProtect,
                                  float edgeThreshold)
{
    if (edgeProtect <= 1.0e-6f || !srcPix)
    {
        return baseFactor;
    }

    const float L = luma709(srcPix[0], srcPix[1], srcPix[2]);
    float g = 0.f;
    if (leftPix)
    {
        g += std::fabs(L - luma709(leftPix[0], leftPix[1], leftPix[2]));
    }
    if (rightPix)
    {
        g += std::fabs(L - luma709(rightPix[0], rightPix[1], rightPix[2]));
    }

    const float thr = std::max(edgeThreshold, 1.0e-5f);
    const float t = clampf(g / thr, 0.f, 1.f);
    const float dampen = 1.f - edgeProtect * t;
    return 1.f + (baseFactor - 1.f) * dampen;
}

float chromaSaturation(const float* rgb)
{
    if (!rgb)
    {
        return 0.f;
    }
    const float mx = std::max(rgb[0], std::max(rgb[1], rgb[2]));
    const float mn = std::min(rgb[0], std::min(rgb[1], rgb[2]));
    return clampf((mx - mn) * 2.f, 0.f, 1.f);
}

float factorWithChromaProtect(float baseFactor, const float* srcPix, float chromaProtect)
{
    if (chromaProtect <= 1.0e-6f || !srcPix)
    {
        return baseFactor;
    }
    const float sat = chromaSaturation(srcPix);
    const float damp = 1.f - clampf(chromaProtect, 0.f, 1.f) * sat;
    return 1.f + (baseFactor - 1.f) * damp;
}

void getCastGains(int preset, float& gr, float& gg, float& gb)
{
    static const float kGains[][3] = {
        {1.f, 1.f, 1.f},
        {0.91f, 1.02f, 1.06f},
        {1.06f, 1.02f, 0.91f},
        {1.04f, 0.90f, 1.04f},
        {1.02f, 0.96f, 1.07f},
        {1.05f, 0.97f, 0.94f},
    };
    const int n = static_cast<int>(sizeof(kGains) / sizeof(kGains[0]));
    const int p = std::max(0, std::min(preset, n - 1));
    gr = kGains[p][0];
    gg = kGains[p][1];
    gb = kGains[p][2];
}

void applyCastGains(float& r, float& g, float& b, int preset, float strength)
{
    if (preset <= 0 || strength <= 1.0e-6f)
    {
        return;
    }
    float gr, gg, gb;
    getCastGains(preset, gr, gg, gb);
    const float t = clampf(strength, 0.f, 1.f);
    r *= 1.f + t * (gr - 1.f);
    g *= 1.f + t * (gg - 1.f);
    b *= 1.f + t * (gb - 1.f);
    r = std::max(r, 0.f);
    g = std::max(g, 0.f);
    b = std::max(b, 0.f);
}

size_t cubeIndex3D(int N, int ri, int gi, int bi)
{
    const size_t r = static_cast<size_t>(std::max(0, std::min(N - 1, ri)));
    const size_t g = static_cast<size_t>(std::max(0, std::min(N - 1, gi)));
    const size_t b = static_cast<size_t>(std::max(0, std::min(N - 1, bi)));
    return (r + static_cast<size_t>(N) * g + static_cast<size_t>(N) * static_cast<size_t>(N) * b) * 3u;
}

void sampleRgbFromLattice(const float* lut, int N, int r0, int g0, int b0, float* out)
{
    const size_t i = cubeIndex3D(N, r0, g0, b0);
    out[0] = lut[i];
    out[1] = lut[i + 1];
    out[2] = lut[i + 2];
}

inline float mapDomainToUnit(float v, float lo, float hi)
{
    const float den = hi - lo;
    if (std::fabs(den) < 1.0e-8f)
    {
        return 0.5f;
    }
    return clampf((v - lo) / den, 0.f, 1.f);
}

void sampleCubeTrilinear(const float* lut,
                         int N,
                         float R,
                         float G,
                         float B,
                         float* out,
                         bool useDomain,
                         const float* dmin,
                         const float* dmax)
{
    if (!lut || N < 2)
    {
        out[0] = R;
        out[1] = G;
        out[2] = B;
        return;
    }
    if (useDomain && dmin && dmax)
    {
        R = mapDomainToUnit(R, dmin[0], dmax[0]);
        G = mapDomainToUnit(G, dmin[1], dmax[1]);
        B = mapDomainToUnit(B, dmin[2], dmax[2]);
    }
    else
    {
        R = clampf(R, 0.f, 1.f);
        G = clampf(G, 0.f, 1.f);
        B = clampf(B, 0.f, 1.f);
    }

    const float scale = static_cast<float>(N - 1);
    R *= scale;
    G *= scale;
    B *= scale;

    const int r0 = static_cast<int>(std::floor(R));
    const int g0 = static_cast<int>(std::floor(G));
    const int b0 = static_cast<int>(std::floor(B));
    const int r1 = std::min(r0 + 1, N - 1);
    const int g1 = std::min(g0 + 1, N - 1);
    const int b1 = std::min(b0 + 1, N - 1);
    const float dr = R - static_cast<float>(r0);
    const float dg = G - static_cast<float>(g0);
    const float db = B - static_cast<float>(b0);

    float c000[3], c100[3], c010[3], c110[3], c001[3], c101[3], c011[3], c111[3];
    sampleRgbFromLattice(lut, N, r0, g0, b0, c000);
    sampleRgbFromLattice(lut, N, r1, g0, b0, c100);
    sampleRgbFromLattice(lut, N, r0, g1, b0, c010);
    sampleRgbFromLattice(lut, N, r1, g1, b0, c110);
    sampleRgbFromLattice(lut, N, r0, g0, b1, c001);
    sampleRgbFromLattice(lut, N, r1, g0, b1, c101);
    sampleRgbFromLattice(lut, N, r0, g1, b1, c011);
    sampleRgbFromLattice(lut, N, r1, g1, b1, c111);

    for (int c = 0; c < 3; ++c)
    {
        const float c00 = c000[c] + dr * (c100[c] - c000[c]);
        const float c10 = c010[c] + dr * (c110[c] - c010[c]);
        const float c01 = c001[c] + dr * (c101[c] - c001[c]);
        const float c11 = c011[c] + dr * (c111[c] - c011[c]);
        const float c0 = c00 + dg * (c10 - c00);
        const float c1 = c01 + dg * (c11 - c01);
        float v = c0 + db * (c1 - c0);
        if (!std::isfinite(v))
        {
            v = 0.f;
        }
        out[c] = clampf(v, -0.25f, 4.f);
    }
}

void trimLine(std::string& s)
{
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
    {
        s.pop_back();
    }
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
    {
        ++i;
    }
    if (i > 0)
    {
        s.erase(0, i);
    }
}

void normalizeCubeDomain(float domainMin[3], float domainMax[3])
{
    for (int i = 0; i < 3; ++i)
    {
        if (domainMax[i] < domainMin[i])
        {
            std::swap(domainMin[i], domainMax[i]);
        }
    }
}

bool loadCube3DLut(const std::string& path,
                   std::vector<float>& out,
                   int& outN,
                   float domainMin[3],
                   float domainMax[3],
                   bool& hasDomain)
{
    out.clear();
    outN = 0;
    hasDomain = false;
    domainMin[0] = domainMin[1] = domainMin[2] = 0.f;
    domainMax[0] = domainMax[1] = domainMax[2] = 1.f;

    if (path.empty())
    {
        return false;
    }

    std::ifstream in(path.c_str(), std::ios::in | std::ios::binary);
    if (!in)
    {
        return false;
    }

    int N = 0;
    size_t expected = 0;
    std::string line;

    while (std::getline(in, line))
    {
        trimLine(line);
        if (line.empty() || line[0] == '#')
        {
            continue;
        }

        std::istringstream ls(line);
        std::string tag;
        ls >> tag;
        if (tag == "LUT_3D_SIZE")
        {
            int newN = 0;
            ls >> newN;
            if (newN < 2 || newN > 256)
            {
                out.clear();
                outN = 0;
                return false;
            }
            N = newN;
            expected = static_cast<size_t>(N) * static_cast<size_t>(N) * static_cast<size_t>(N) * 3u;
            out.clear();
            out.reserve(expected);
            continue;
        }
        if (tag == "TITLE" || tag == "VERSION")
        {
            continue;
        }
        if (tag == "DOMAIN_MIN")
        {
            float a = 0.f, b = 0.f, c = 0.f;
            if (ls >> a >> b >> c)
            {
                domainMin[0] = a;
                domainMin[1] = b;
                domainMin[2] = c;
                hasDomain = true;
            }
            continue;
        }
        if (tag == "DOMAIN_MAX")
        {
            float a = 0.f, b = 0.f, c = 0.f;
            if (ls >> a >> b >> c)
            {
                domainMax[0] = a;
                domainMax[1] = b;
                domainMax[2] = c;
                hasDomain = true;
            }
            continue;
        }

        if (N < 2 || expected == 0)
        {
            continue;
        }
        if (out.size() >= expected)
        {
            break;
        }

        float a = 0.f, b = 0.f, c = 0.f;
        std::istringstream dataLine(line);
        if (!(dataLine >> a >> b >> c))
        {
            continue;
        }
        out.push_back(a);
        out.push_back(b);
        out.push_back(c);
    }

    if (N < 2 || expected == 0 || out.size() < expected)
    {
        out.clear();
        outN = 0;
        hasDomain = false;
        return false;
    }
    if (out.size() > expected)
    {
        out.resize(expected);
    }
    if (hasDomain)
    {
        normalizeCubeDomain(domainMin, domainMax);
    }
    outN = N;
    return true;
}

class StripeColumnProcessor : public OFX::ImageProcessor
{
public:
    explicit StripeColumnProcessor(OFX::ImageEffect& instance);

    void setSrcImg(OFX::Image* src) { _srcImg = src; }
    void setBounds(const OfxRectI& b) { _bounds = b; }
    void setFactors(const std::vector<float>* f) { _factors = f; }

    void setEdgeProtect(float v) { _edgeProtect = v; }
    void setEdgeThreshold(float v) { _edgeThreshold = v; }
    void setOutputMix(float v) { _outputMix = v; }
    void setScratchReduce(float v) { _scratchReduce = v; }
    void setScratchRadius(int v) { _scratchRadius = v; }
    void setScratchThreshold(float v) { _scratchThreshold = v; }
    void setChromaProtect(float v) { _chromaProtect = v; }
    void setCastPreset(int v) { _castPreset = v; }
    void setCastStrength(float v) { _castStrength = v; }
    void setLutCube(const float* data, int n, bool useDomain, const float* dmin, const float* dmax)
    {
        _lutCube = data;
        _lutN = n;
        _lutUseDomain = useDomain && dmin && dmax;
        if (_lutUseDomain)
        {
            _lutDmin[0] = dmin[0];
            _lutDmin[1] = dmin[1];
            _lutDmin[2] = dmin[2];
            _lutDmax[0] = dmax[0];
            _lutDmax[1] = dmax[1];
            _lutDmax[2] = dmax[2];
        }
    }
    void setLutMix(float v) { _lutMix = v; }

    void multiThreadProcessImages(OfxRectI procWindow) override;

private:
    OFX::Image* _srcImg;
    OfxRectI _bounds;
    const std::vector<float>* _factors;

    float _edgeProtect;
    float _edgeThreshold;
    float _outputMix;
    float _scratchReduce;
    int _scratchRadius;
    float _scratchThreshold;
    float _chromaProtect;
    int _castPreset;
    float _castStrength;
    const float* _lutCube;
    int _lutN;
    float _lutMix;
    bool _lutUseDomain;
    float _lutDmin[3];
    float _lutDmax[3];
};

StripeColumnProcessor::StripeColumnProcessor(OFX::ImageEffect& instance)
    : OFX::ImageProcessor(instance)
    , _srcImg(0)
    , _factors(0)
    , _edgeProtect(0.f)
    , _edgeThreshold(0.08f)
    , _outputMix(1.f)
    , _scratchReduce(0.f)
    , _scratchRadius(2)
    , _scratchThreshold(0.04f)
    , _chromaProtect(0.f)
    , _castPreset(0)
    , _castStrength(0.f)
    , _lutCube(0)
    , _lutN(0)
    , _lutMix(0.f)
    , _lutUseDomain(false)
    , _lutDmin{0.f, 0.f, 0.f}
    , _lutDmax{1.f, 1.f, 1.f}
{
    _bounds.x1 = _bounds.y1 = _bounds.x2 = _bounds.y2 = 0;
}

void StripeColumnProcessor::multiThreadProcessImages(OfxRectI procWindow)
{
    if (!_srcImg || !_dstImg || !_factors)
    {
        return;
    }

    const int bx1 = _bounds.x1;
    const int bx2 = _bounds.x2;
    const int bw = bx2 - bx1;

    const int rScr = std::max(0, std::min(_scratchRadius, 4));
    const int win = 2 * rScr + 1;

    for (int y = procWindow.y1; y < procWindow.y2; ++y)
    {
        if (_effect.abort())
        {
            break;
        }

        float* dstPix = static_cast<float*>(_dstImg->getPixelAddress(procWindow.x1, y));

        for (int x = procWindow.x1; x < procWindow.x2; ++x)
        {
            const float* srcPix = static_cast<const float*>(_srcImg->getPixelAddress(x, y));
            const int xi = x - bx1;
            float baseF = 1.f;
            if (xi >= 0 && xi < bw)
            {
                baseF = (*_factors)[static_cast<size_t>(xi)];
            }

            const float* leftPix =
                (x > bx1) ? static_cast<const float*>(_srcImg->getPixelAddress(x - 1, y)) : nullptr;
            const float* rightPix =
                (x < bx2 - 1) ? static_cast<const float*>(_srcImg->getPixelAddress(x + 1, y)) : nullptr;

            const float fEdge = columnFactorWithEdgeProtect(
                srcPix, leftPix, rightPix, baseF, _edgeProtect, _edgeThreshold);
            const float fCol = factorWithChromaProtect(fEdge, srcPix, _chromaProtect);

            float o0, o1, o2, o3;
            if (srcPix)
            {
                o0 = srcPix[0] * fCol;
                o1 = srcPix[1] * fCol;
                o2 = srcPix[2] * fCol;
                o3 = srcPix[3];

                if (_scratchReduce > 1.0e-5f && rScr > 0 && win <= 9)
                {
                    float bufR[9], bufG[9], bufB[9];
                    int n = 0;
                    for (int k = -rScr; k <= rScr; ++k)
                    {
                        const int xx = x + k;
                        if (xx < bx1 || xx >= bx2)
                        {
                            continue;
                        }
                        const int xik = xx - bx1;
                        const float* sp =
                            static_cast<const float*>(_srcImg->getPixelAddress(xx, y));
                        if (!sp)
                        {
                            continue;
                        }
                        float fk = 1.f;
                        if (xik >= 0 && xik < bw)
                        {
                            fk = (*_factors)[static_cast<size_t>(xik)];
                        }
                        bufR[n] = sp[0] * fk;
                        bufG[n] = sp[1] * fk;
                        bufB[n] = sp[2] * fk;
                        ++n;
                    }
                    if (n >= 3)
                    {
                        const float mR = medianFloats(bufR, n);
                        const float mG = medianFloats(bufG, n);
                        const float mB = medianFloats(bufB, n);
                        const float d =
                            std::max(std::fabs(o0 - mR), std::max(std::fabs(o1 - mG), std::fabs(o2 - mB)));
                        const float thr = std::max(_scratchThreshold, 1.0e-5f);
                        const float w =
                            _scratchReduce * clampf((d - thr) / (thr + 1.0e-4f), 0.f, 1.f);
                        o0 = o0 + w * (mR - o0);
                        o1 = o1 + w * (mG - o1);
                        o2 = o2 + w * (mB - o2);
                    }
                }

                const float mx = clampf(_outputMix, 0.f, 1.f);
                float r = srcPix[0] + mx * (o0 - srcPix[0]);
                float g = srcPix[1] + mx * (o1 - srcPix[1]);
                float b = srcPix[2] + mx * (o2 - srcPix[2]);

                applyCastGains(r, g, b, _castPreset, _castStrength);

                if (_lutCube && _lutN >= 2 && _lutMix > 1.0e-6f)
                {
                    float lutRgb[3];
                    sampleCubeTrilinear(
                        _lutCube, _lutN, r, g, b, lutRgb, _lutUseDomain, _lutDmin, _lutDmax);
                    const float lm = clampf(_lutMix, 0.f, 1.f);
                    r = r + lm * (lutRgb[0] - r);
                    g = g + lm * (lutRgb[1] - g);
                    b = b + lm * (lutRgb[2] - b);
                }

                dstPix[0] = clampf(r, 0.f, 4.f);
                dstPix[1] = clampf(g, 0.f, 4.f);
                dstPix[2] = clampf(b, 0.f, 4.f);
                dstPix[3] = o3;
            }
            else
            {
                dstPix[0] = dstPix[1] = dstPix[2] = dstPix[3] = 0.f;
            }

            dstPix += 4;
        }
    }
}

} // namespace

class FilmStripeCleanPlugin : public OFX::ImageEffect
{
public:
    explicit FilmStripeCleanPlugin(OfxImageEffectHandle handle);

    void render(const OFX::RenderArguments& args) override;
    void getFramesNeeded(const OFX::FramesNeededArguments& args, OFX::FramesNeededSetter& framesNeeded) override;
    bool isIdentity(const OFX::IsIdentityArguments& args,
                    OFX::Clip*& identityClip,
                    double& identityTime) override;

private:
    OFX::Clip* m_dstClip;
    OFX::Clip* m_srcClip;

    OFX::DoubleParam* m_strength;
    OFX::IntParam* m_profileRadius;
    OFX::DoubleParam* m_maxStretch;

    OFX::IntParam* m_ignoreMargin;
    OFX::IntParam* m_smoothFactors;
    OFX::DoubleParam* m_edgeProtect;
    OFX::DoubleParam* m_edgeThreshold;
    OFX::DoubleParam* m_scratchReduce;
    OFX::IntParam* m_scratchRadius;
    OFX::DoubleParam* m_scratchThreshold;
    OFX::DoubleParam* m_outputMix;
    OFX::DoubleParam* m_temporalBlend;
    OFX::DoubleParam* m_chromaProtect;

    OFX::ChoiceParam* m_castPreset;
    OFX::DoubleParam* m_castStrength;
    OFX::StringParam* m_lutPath;
    OFX::DoubleParam* m_lutMix;

    std::string m_cachedLutPath;
    std::vector<float> m_lutCubeCache;
    int m_lutN;
    float m_lutDomainMin[3];
    float m_lutDomainMax[3];
    bool m_lutHasDomain;
};

FilmStripeCleanPlugin::FilmStripeCleanPlugin(OfxImageEffectHandle handle)
    : ImageEffect(handle)
{
    m_dstClip = fetchClip(kOfxImageEffectOutputClipName);
    m_srcClip = fetchClip(kOfxImageEffectSimpleSourceClipName);

    m_strength = fetchDoubleParam("strength");
    m_profileRadius = fetchIntParam("profileRadius");
    m_maxStretch = fetchDoubleParam("maxStretch");

    m_ignoreMargin = fetchIntParam("ignoreMargin");
    m_smoothFactors = fetchIntParam("smoothFactors");
    m_edgeProtect = fetchDoubleParam("edgeProtect");
    m_edgeThreshold = fetchDoubleParam("edgeThreshold");
    m_scratchReduce = fetchDoubleParam("scratchReduce");
    m_scratchRadius = fetchIntParam("scratchRadius");
    m_scratchThreshold = fetchDoubleParam("scratchThreshold");
    m_outputMix = fetchDoubleParam("outputMix");
    m_temporalBlend = fetchDoubleParam("temporalBlend");
    m_chromaProtect = fetchDoubleParam("chromaProtect");

    m_castPreset = fetchChoiceParam("castPreset");
    m_castStrength = fetchDoubleParam("castStrength");
    m_lutPath = fetchStringParam("lutPath");
    m_lutMix = fetchDoubleParam("lutMix");

    m_lutN = 0;
    m_lutHasDomain = false;
    m_lutDomainMin[0] = m_lutDomainMin[1] = m_lutDomainMin[2] = 0.f;
    m_lutDomainMax[0] = m_lutDomainMax[1] = m_lutDomainMax[2] = 1.f;
}

void FilmStripeCleanPlugin::getFramesNeeded(const OFX::FramesNeededArguments& args,
                                            OFX::FramesNeededSetter& framesNeeded)
{
    const double tb = m_temporalBlend->getValueAtTime(args.time);
    OfxRangeD range;
    if (tb > 1.0e-6)
    {
        range.min = args.time - 1.0;
        range.max = args.time + 1.0;
    }
    else
    {
        range.min = args.time;
        range.max = args.time;
    }
    framesNeeded.setFramesNeeded(*m_srcClip, range);
}

void FilmStripeCleanPlugin::render(const OFX::RenderArguments& args)
{
    if ((m_dstClip->getPixelDepth() != OFX::eBitDepthFloat) ||
        (m_dstClip->getPixelComponents() != OFX::ePixelComponentRGBA))
    {
        OFX::throwSuiteStatusException(kOfxStatErrUnsupported);
    }

    std::unique_ptr<OFX::Image> dst(m_dstClip->fetchImage(args.time));
    std::unique_ptr<OFX::Image> src(m_srcClip->fetchImage(args.time));

    if (!dst.get() || !src.get())
    {
        OFX::throwSuiteStatusException(kOfxStatFailed);
    }

    if (src->getPixelDepth() != dst->getPixelDepth() ||
        src->getPixelComponents() != dst->getPixelComponents())
    {
        OFX::throwSuiteStatusException(kOfxStatErrValue);
    }

    const double strength = m_strength->getValueAtTime(args.time);
    const int radius = m_profileRadius->getValueAtTime(args.time);
    const double maxStretch = m_maxStretch->getValueAtTime(args.time);
    const int ignoreMargin = m_ignoreMargin->getValueAtTime(args.time);
    const int smoothFactors = m_smoothFactors->getValueAtTime(args.time);
    const double edgeProtect = m_edgeProtect->getValueAtTime(args.time);
    const double edgeThreshold = m_edgeThreshold->getValueAtTime(args.time);
    const double scratchReduce = m_scratchReduce->getValueAtTime(args.time);
    const int scratchRadius = m_scratchRadius->getValueAtTime(args.time);
    const double scratchThreshold = m_scratchThreshold->getValueAtTime(args.time);
    const double outputMix = m_outputMix->getValueAtTime(args.time);
    const double temporalBlend = m_temporalBlend->getValueAtTime(args.time);
    const double chromaProtect = m_chromaProtect->getValueAtTime(args.time);
    int castPreset = 0;
    m_castPreset->getValueAtTime(args.time, castPreset);
    const double castStrength = m_castStrength->getValueAtTime(args.time);
    std::string lutPath;
    m_lutPath->getValueAtTime(args.time, lutPath);
    const double lutMix = m_lutMix->getValueAtTime(args.time);

    if (lutPath != m_cachedLutPath)
    {
        m_lutCubeCache.clear();
        m_lutN = 0;
        m_lutHasDomain = false;
        m_lutDomainMin[0] = m_lutDomainMin[1] = m_lutDomainMin[2] = 0.f;
        m_lutDomainMax[0] = m_lutDomainMax[1] = m_lutDomainMax[2] = 1.f;
        if (!lutPath.empty())
        {
            if (!loadCube3DLut(lutPath,
                               m_lutCubeCache,
                               m_lutN,
                               m_lutDomainMin,
                               m_lutDomainMax,
                               m_lutHasDomain))
            {
                m_lutCubeCache.clear();
                m_lutN = 0;
                m_lutHasDomain = false;
            }
        }
        m_cachedLutPath = lutPath;
    }

    const OfxRectI bounds = src->getBounds();
    const int w = bounds.x2 - bounds.x1;
    if (w <= 0)
    {
        return;
    }

    std::unique_ptr<OFX::Image> srcPrev;
    std::unique_ptr<OFX::Image> srcNext;
    if (temporalBlend > 1.0e-6)
    {
        srcPrev.reset(m_srcClip->fetchImage(args.time - 1.0));
        srcNext.reset(m_srcClip->fetchImage(args.time + 1.0));
    }

    std::vector<float> colMean;
    buildColumnMeansTemporal(
        srcPrev.get(), src.get(), srcNext.get(), bounds, static_cast<float>(temporalBlend), colMean);

    std::vector<float> factors;
    buildColumnFactors(colMean, radius, static_cast<float>(strength), static_cast<float>(maxStretch), factors);

    applyMarginNeutral(factors, ignoreMargin);

    if (smoothFactors > 0)
    {
        std::vector<float> smoothed;
        boxSmooth1D(factors, smoothFactors, smoothed);
        factors.swap(smoothed);
    }

    StripeColumnProcessor proc(*this);
    proc.setDstImg(dst.get());
    proc.setSrcImg(src.get());
    proc.setBounds(bounds);
    proc.setFactors(&factors);
    proc.setEdgeProtect(static_cast<float>(edgeProtect));
    proc.setEdgeThreshold(static_cast<float>(edgeThreshold));
    proc.setOutputMix(static_cast<float>(outputMix));
    proc.setScratchReduce(static_cast<float>(scratchReduce));
    proc.setScratchRadius(scratchRadius);
    proc.setScratchThreshold(static_cast<float>(scratchThreshold));
    proc.setChromaProtect(static_cast<float>(chromaProtect));
    proc.setCastPreset(castPreset);
    proc.setCastStrength(static_cast<float>(castStrength));
    proc.setLutMix(static_cast<float>(lutMix));
    if (!m_lutCubeCache.empty() && m_lutN >= 2)
    {
        proc.setLutCube(
            m_lutCubeCache.data(), m_lutN, m_lutHasDomain, m_lutDomainMin, m_lutDomainMax);
    }
    else
    {
        proc.setLutCube(0, 0, false, 0, 0);
    }
    proc.setGPURenderArgs(args);
    proc.setRenderWindow(args.renderWindow);
    proc.process();
}

bool FilmStripeCleanPlugin::isIdentity(const OFX::IsIdentityArguments& args,
                                       OFX::Clip*& identityClip,
                                       double& identityTime)
{
    const double mix = m_outputMix->getValueAtTime(args.time);
    if (mix <= 1.0e-6)
    {
        identityClip = m_srcClip;
        identityTime = args.time;
        return true;
    }

    const double s = m_strength->getValueAtTime(args.time);
    const double scr = m_scratchReduce->getValueAtTime(args.time);
    int castPr = 0;
    m_castPreset->getValueAtTime(args.time, castPr);
    const double castStr = m_castStrength->getValueAtTime(args.time);
    std::string lutP;
    m_lutPath->getValueAtTime(args.time, lutP);
    const double lutMx = m_lutMix->getValueAtTime(args.time);

    const bool castOn = (castPr > 0) && (castStr > 1.0e-6);
    const bool lutOn = (lutMx > 1.0e-6) && !lutP.empty();

    if (s <= 1.0e-6 && scr <= 1.0e-6 && !castOn && !lutOn)
    {
        identityClip = m_srcClip;
        identityTime = args.time;
        return true;
    }

    return false;
}

FilmStripeCleanPluginFactory::FilmStripeCleanPluginFactory()
    : OFX::PluginFactoryHelper<FilmStripeCleanPluginFactory>(kPluginIdentifier, kPluginVersionMajor, kPluginVersionMinor)
{
}

void FilmStripeCleanPluginFactory::describe(OFX::ImageEffectDescriptor& desc)
{
    desc.setLabels(kPluginName, kPluginName, kPluginName);
    desc.setPluginGrouping(kPluginGrouping);
    desc.setPluginDescription(kPluginDescription);

    desc.addSupportedContext(OFX::eContextFilter);
    desc.addSupportedContext(OFX::eContextGeneral);

    desc.addSupportedBitDepth(OFX::eBitDepthFloat);

    desc.setSingleInstance(false);
    desc.setHostFrameThreading(false);
    desc.setSupportsMultiResolution(kSupportsMultiResolution);
    desc.setSupportsTiles(kSupportsTiles);
    desc.setTemporalClipAccess(true);
    desc.setRenderTwiceAlways(false);
    desc.setSupportsMultipleClipPARs(kSupportsMultipleClipPARs);

    desc.setSupportsOpenCLRender(false);
#ifndef __APPLE__
    desc.setSupportsCudaRender(false);
#endif
#ifdef __APPLE__
    desc.setSupportsMetalRender(false);
#endif

    desc.setNoSpatialAwareness(false);
}

void FilmStripeCleanPluginFactory::describeInContext(OFX::ImageEffectDescriptor& desc, OFX::ContextEnum /*context*/)
{
    OFX::ClipDescriptor* srcClip = desc.defineClip(kOfxImageEffectSimpleSourceClipName);
    srcClip->addSupportedComponent(OFX::ePixelComponentRGBA);
    srcClip->setTemporalClipAccess(true);
    srcClip->setSupportsTiles(kSupportsTiles);
    srcClip->setIsMask(false);

    OFX::ClipDescriptor* dstClip = desc.defineClip(kOfxImageEffectOutputClipName);
    dstClip->addSupportedComponent(OFX::ePixelComponentRGBA);
    dstClip->addSupportedComponent(OFX::ePixelComponentAlpha);
    dstClip->setSupportsTiles(kSupportsTiles);

    OFX::PageParamDescriptor* page = desc.definePageParam("Controls");

    OFX::DoubleParamDescriptor* strength = desc.defineDoubleParam("strength");
    strength->setLabels("Strength", "Strength", "Strength");
    strength->setHint("How strongly to apply the automatic per-column luminance correction.");
    strength->setDefault(0.65);
    strength->setRange(0, 1);
    strength->setIncrement(0.01);
    strength->setDisplayRange(0, 1);
    page->addChild(*strength);

    OFX::IntParamDescriptor* rad = desc.defineIntParam("profileRadius");
    rad->setLabels("Profile width", "Profile width", "Profile width");
    rad->setHint(
        "Half-width in pixels used to estimate the smooth column profile. Wider values treat only "
        "slowly-varying stripes as defects; narrow values react to finer column structure.");
    rad->setDefault(48);
    rad->setRange(2, 1024);
    rad->setDisplayRange(8, 256);
    page->addChild(*rad);

    OFX::DoubleParamDescriptor* stretch = desc.defineDoubleParam("maxStretch");
    stretch->setLabels("Max correction", "Max correction", "Max correction");
    stretch->setHint("Limits per-column multiplicative gain to reduce pumping on natural vertical gradients.");
    stretch->setDefault(1.12);
    stretch->setRange(1.0, 2.0);
    stretch->setIncrement(0.01);
    stretch->setDisplayRange(1.0, 1.35);
    page->addChild(*stretch);

    OFX::DoubleParamDescriptor* tb = desc.defineDoubleParam("temporalBlend");
    tb->setLabels("Temporal profile", "Temporal profile", "Temporal profile");
    tb->setHint(
        "Blend the column luminance profile with the average of previous and next frame (reduces "
        "flickering stripes). Uses ±1 frame when above 0.");
    tb->setDefault(0);
    tb->setRange(0, 1);
    tb->setIncrement(0.01);
    tb->setDisplayRange(0, 1);
    page->addChild(*tb);

    OFX::GroupParamDescriptor* refine = desc.defineGroupParam("refine");
    refine->setLabels("Refinement", "Refinement", "Refinement");
    refine->setOpen(true);
    refine->setHint("Margin handling, smoothing of correction factors, and edge-aware damping.");
    page->addChild(*refine);

    OFX::IntParamDescriptor* margin = desc.defineIntParam("ignoreMargin");
    margin->setLabels("Ignore margins", "Ignore margins", "Ignore margins");
    margin->setHint(
        "Number of columns on the left and right that receive no column correction (e.g. perforation, "
        "damaged edges, or letterbox pillars).");
    margin->setDefault(0);
    margin->setRange(0, 512);
    margin->setDisplayRange(0, 64);
    margin->setParent(*refine);
    page->addChild(*margin);

    OFX::IntParamDescriptor* sf = desc.defineIntParam("smoothFactors");
    sf->setLabels("Smooth factors", "Smooth factors", "Smooth factors");
    sf->setHint("Horizontal box smooth of per-column correction factors to avoid zippering between adjacent columns.");
    sf->setDefault(2);
    sf->setRange(0, 64);
    sf->setDisplayRange(0, 16);
    sf->setParent(*refine);
    page->addChild(*sf);

    OFX::DoubleParamDescriptor* ep = desc.defineDoubleParam("edgeProtect");
    ep->setLabels("Edge protect", "Edge protect", "Edge protect");
    ep->setHint(
        "Reduces column correction where horizontal luma changes are strong, to preserve real vertical "
        "structure (doors, poles, etc.).");
    ep->setDefault(0.35);
    ep->setRange(0, 1);
    ep->setIncrement(0.01);
    ep->setDisplayRange(0, 1);
    ep->setParent(*refine);
    page->addChild(*ep);

    OFX::DoubleParamDescriptor* eth = desc.defineDoubleParam("edgeThreshold");
    eth->setLabels("Edge threshold", "Edge threshold", "Edge threshold");
    eth->setHint("Typical horizontal luma gradient scale above which edge protection ramps up (linear float).");
    eth->setDefault(0.06);
    eth->setRange(1.0e-4, 1.0);
    eth->setIncrement(0.005);
    eth->setDisplayRange(0.02, 0.2);
    eth->setParent(*refine);
    page->addChild(*eth);

    OFX::DoubleParamDescriptor* cp = desc.defineDoubleParam("chromaProtect");
    cp->setLabels("Chroma protect", "Chroma protect", "Chroma protect");
    cp->setHint(
        "Reduces per-column correction on strongly saturated pixels to avoid color shifts on "
        "vibrant costumes and graphics.");
    cp->setDefault(0.4);
    cp->setRange(0, 1);
    cp->setIncrement(0.01);
    cp->setDisplayRange(0, 1);
    cp->setParent(*refine);
    page->addChild(*cp);

    OFX::GroupParamDescriptor* scratch = desc.defineGroupParam("scratches");
    scratch->setLabels("Thin lines", "Thin lines", "Thin lines");
    scratch->setOpen(false);
    scratch->setHint(
        "Optional horizontal-median pull on column-corrected pixels where channels deviate from a local "
        "median (helps fine vertical scratches, not wide banding).");
    page->addChild(*scratch);

    OFX::DoubleParamDescriptor* sr = desc.defineDoubleParam("scratchReduce");
    sr->setLabels("Line reduce", "Line reduce", "Line reduce");
    sr->setHint("Strength of thin vertical outlier reduction (0 = off).");
    sr->setDefault(0.25);
    sr->setRange(0, 1);
    sr->setIncrement(0.01);
    sr->setDisplayRange(0, 1);
    sr->setParent(*scratch);
    page->addChild(*sr);

    OFX::IntParamDescriptor* srad = desc.defineIntParam("scratchRadius");
    srad->setLabels("Line radius", "Line radius", "Line radius");
    srad->setHint("Half-width of the horizontal median window (pixels).");
    srad->setDefault(2);
    srad->setRange(1, 4);
    srad->setDisplayRange(1, 4);
    srad->setParent(*scratch);
    page->addChild(*srad);

    OFX::DoubleParamDescriptor* sth = desc.defineDoubleParam("scratchThreshold");
    sth->setLabels("Line threshold", "Line threshold", "Line threshold");
    sth->setHint("Minimum channel deviation from local median before line reduction kicks in.");
    sth->setDefault(0.035);
    sth->setRange(0, 1);
    sth->setIncrement(0.001);
    sth->setDisplayRange(0.01, 0.15);
    sth->setParent(*scratch);
    page->addChild(*sth);

    OFX::DoubleParamDescriptor* om = desc.defineDoubleParam("outputMix");
    om->setLabels("Effect mix", "Effect mix", "Effect mix");
    om->setHint("Blend between original (0) and processed image (1).");
    om->setDefault(1);
    om->setRange(0, 1);
    om->setIncrement(0.01);
    om->setDisplayRange(0, 1);
    page->addChild(*om);

    OFX::GroupParamDescriptor* colorGroup = desc.defineGroupParam("colorCast");
    colorGroup->setLabels("Farbe / LUT", "Farbe / LUT", "Farbe / LUT");
    colorGroup->setOpen(false);
    colorGroup->setHint("Eingebaute Farbstich-Korrektur (RGB-Gewichtung) und optionale 3D-LUT (.cube).");
    page->addChild(*colorGroup);

    OFX::ChoiceParamDescriptor* castPr = desc.defineChoiceParam("castPreset");
    castPr->setLabels("Farbstich-Preset", "Farbstich-Preset", "Farbstich-Preset");
    castPr->setHint("Schnelle RGB-Anpassung typischer Scanner-/Filmstiche (vor LUT).");
    castPr->appendOption("Keines");
    castPr->appendOption("Rotstich mildern");
    castPr->appendOption("Blaustich / kalt mildern");
    castPr->appendOption("Grünstich mildern");
    castPr->appendOption("Gelb / warm entzerren");
    castPr->appendOption("Sepia / warm abdunkeln");
    castPr->setDefault(0);
    castPr->setParent(*colorGroup);
    page->addChild(*castPr);

    OFX::DoubleParamDescriptor* castSt = desc.defineDoubleParam("castStrength");
    castSt->setLabels("Stich-Intensitaet", "Stich-Intensitaet", "Stich-Intensitaet");
    castSt->setHint("Mischung des gewaehlten Presets (0 = aus).");
    castSt->setDefault(0.5);
    castSt->setRange(0, 1);
    castSt->setIncrement(0.01);
    castSt->setDisplayRange(0, 1);
    castSt->setParent(*colorGroup);
    page->addChild(*castSt);

    OFX::StringParamDescriptor* lutP = desc.defineStringParam("lutPath");
    lutP->setLabels("3D LUT (.cube)", "3D LUT (.cube)", "3D LUT (.cube)");
    lutP->setHint(
        "Pfad zu einer Adobe/Iridas-3D LUT (.cube). Unterstuetzt LUT_3D_SIZE, DOMAIN_MIN/MAX und "
        "bis 256^3 Eintraege. Leer = aus.");
    lutP->setStringType(OFX::eStringTypeFilePath);
    lutP->setDefault("");
    lutP->setParent(*colorGroup);
    page->addChild(*lutP);

    OFX::DoubleParamDescriptor* lutM = desc.defineDoubleParam("lutMix");
    lutM->setLabels("LUT Mischung", "LUT Mischung", "LUT Mischung");
    lutM->setHint("Anteil der 3D-LUT nach Preset (0 = LUT aus, 1 = volle LUT).");
    lutM->setDefault(1);
    lutM->setRange(0, 1);
    lutM->setIncrement(0.01);
    lutM->setDisplayRange(0, 1);
    lutM->setParent(*colorGroup);
    page->addChild(*lutM);
}

OFX::ImageEffect* FilmStripeCleanPluginFactory::createInstance(OfxImageEffectHandle handle, OFX::ContextEnum /*context*/)
{
    return new FilmStripeCleanPlugin(handle);
}

void OFX::Plugin::getPluginIDs(OFX::PluginFactoryArray& factoryArray)
{
    static FilmStripeCleanPluginFactory filmStripeCleanPluginFactory;
    factoryArray.push_back(&filmStripeCleanPluginFactory);
}
