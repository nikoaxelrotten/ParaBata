#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#define PB_DEBUG 1
#include "../Source/Separator.h"

namespace
{
uint16_t u16 (const std::vector<uint8_t>& b, size_t p)
{
    return (uint16_t) (b[p] | (uint16_t) b[p + 1] << 8);
}
uint32_t u32 (const std::vector<uint8_t>& b, size_t p)
{
    return (uint32_t) b[p] | (uint32_t) b[p + 1] << 8
         | (uint32_t) b[p + 2] << 16 | (uint32_t) b[p + 3] << 24;
}
struct Wav
{
    double sampleRate = 0.0;
    int channels = 0;
    std::vector<float> left, right;
};
bool readWav (const std::string& path, Wav& w)
{
    std::ifstream f (path, std::ios::binary);
    if (! f) { std::cerr << "No se pudo abrir el WAV.\n"; return false; }
    std::vector<uint8_t> b ((std::istreambuf_iterator<char> (f)), {});
    if (b.size() < 44 || std::memcmp (b.data(), "RIFF", 4) != 0 || std::memcmp (b.data() + 8, "WAVE", 4) != 0)
    { std::cerr << "WAV RIFF invalido.\n"; return false; }
    uint16_t format = 0, channels = 0, bits = 0, align = 0;
    uint32_t rate = 0;
    size_t dataStart = 0, dataSize = 0;
    for (size_t p = 12; p + 8 <= b.size();)
    {
        const uint32_t size = u32 (b, p + 4);
        const size_t body = p + 8;
        if (body + size > b.size()) break;
        if (std::memcmp (b.data() + p, "fmt ", 4) == 0 && size >= 16)
        {
            format = u16 (b, body); channels = u16 (b, body + 2); rate = u32 (b, body + 4);
            align = u16 (b, body + 12); bits = u16 (b, body + 14);
            if (format == 0xfffe && size >= 40) format = u16 (b, body + 24);
        }
        else if (std::memcmp (b.data() + p, "data", 4) == 0) { dataStart = body; dataSize = size; }
        p = body + size + (size & 1u);
    }
    if ((format != 1 && format != 3) || channels == 0 || rate == 0 || align == 0 || dataSize == 0
        || !((format == 1 && (bits == 16 || bits == 24 || bits == 32)) || (format == 3 && bits == 32)))
    { std::cerr << "Formato WAV no soportado.\n"; return false; }
    const size_t frames = dataSize / align;
    const int bytes = bits / 8;
    auto decode = [&] (size_t p) -> float
    {
        if (format == 3) { float v; std::memcpy (&v, b.data() + p, 4); return std::isfinite (v) ? v : 0.0f; }
        if (bits == 16) return (float) (int16_t) u16 (b, p) / 32768.0f;
        if (bits == 24) { int32_t v = (int32_t)((uint32_t)b[p] | (uint32_t)b[p+1]<<8 | (uint32_t)b[p+2]<<16); if (v & 0x800000) v |= (int32_t)0xff000000; return (float)v / 8388608.0f; }
        return (float)(int32_t)u32 (b, p) / 2147483648.0f;
    };
    w.sampleRate = rate; w.channels = channels; w.left.resize (frames); w.right.resize (frames);
    for (size_t i = 0; i < frames; ++i) { const size_t p = dataStart + i * align; w.left[i] = decode(p); w.right[i] = channels > 1 ? decode(p + bytes) : w.left[i]; }
    return true;
}
struct Result { int onsets = 0, kicks = 0; std::vector<double> onsetMs, hitMs; std::vector<std::array<double, 14>> rows; std::vector<std::pair<double, int>> allHits; };
Result run (const Wav& src, int gapMs, double rearmMinMs, double rearmStableMs, double rearmMultiplier)
{
    const int gap = gapMs < 0 ? 0 : (int)std::lround (gapMs * 0.001 * src.sampleRate);
    const size_t secondAt = gapMs < 0 ? src.left.size() : (size_t)gap;
    const size_t total = src.left.size() + (gapMs < 0 ? 0 : secondAt) + (size_t)(0.25 * src.sampleRate);
    std::vector<float> l(total, 0.0f), r(total, 0.0f);
    for (size_t i = 0; i < src.left.size(); ++i) { l[i] += src.left[i]; r[i] += src.right[i]; }
    if (gapMs >= 0)
        for (size_t i = 0; i < src.left.size(); ++i) { l[secondAt + i] += src.left[i]; r[secondAt + i] += src.right[i]; }

    pb::Separator sep;
    sep.debugDisablePreviousSubtraction = true; // aisla la deteccion del problema de resta espectral
    sep.debugRearmMinMs = rearmMinMs;
    sep.debugRearmStableMs = rearmStableMs;
    sep.debugRearmMultiplier = rearmMultiplier;
    sep.prepare (src.sampleRate);
    pb::SepParams params;
    constexpr int block = 512;
    std::array<float, block> outL[pb::kStems], outR[pb::kStems];
    float* outLp[pb::kStems]; float* outRp[pb::kStems];
    for (int c = 0; c < pb::kStems; ++c) { outLp[c] = outL[c].data(); outRp[c] = outR[c].data(); }
    pb::Hit hits[pb::Separator::kMaxHits];
    int64_t absolute = 0;
    Result result;
    for (size_t start = 0; start < total; start += block)
    {
        const int n = (int)std::min<size_t> (block, total - start);
        int count = 0;
        sep.process (l.data() + start, r.data() + start, n, outLp, outRp, params, hits, count);
        for (int h = 0; h < count; ++h)
        {
            const double hitTime = 1000.0 * (absolute + hits[h].offset) / src.sampleRate;
            result.allHits.push_back ({ hitTime, hits[h].cls });
            if (hits[h].cls == pb::Kick) { ++result.kicks; result.hitMs.push_back (hitTime); }
        }
        absolute += n;
    }
    for (const auto& d : sep.debug) { result.onsetMs.push_back (1000.0 * d[0] / src.sampleRate); result.rows.push_back (d); }
    result.onsets = (int)result.onsetMs.size();
    return result;
}
}
int main (int argc, char** argv)
{
    if (argc < 2) { std::cout << "Uso: test_kick_rearm.exe \"ruta\\al\\kick.wav\"\n"; return 2; }
    Wav src;
    if (!readWav (argv[1], src)) return 1;
    std::cout << std::fixed << std::setprecision (2);
    std::cout << "Fuente: " << argv[1] << "\nSample rate: " << src.sampleRate << " Hz | duracion: " << (1000.0 * src.left.size() / src.sampleRate) << " ms\n";
    std::cout << "Se superponen dos copias identicas del mismo golpe, sin alterar el audio fuente.\n";
    std::cout << "Barrido de rearme: se varia el nivel de histeresis y se mantiene SIN_RESTA.\n";
    std::cout << "Multiplicador mayor = permite rearmar mientras queda mas cola residual.\n\n";
    const double multipliers[] = { 1.5, 2.0, 2.5, 3.0, 4.0, 6.0 };
    const double minMs[] = { 0.0, 4.0, 8.0 };
    const double stableMs[] = { 1.0, 2.0 };
    const int gaps[] = { -1, 30, 34, 36, 38, 40 };
    std::cout << "Nivel\\tMinimo\\tEstable\\tGap\\tOnsets\\tKICKs\\tOnsets(ms)\\tDisparos(ms:clase)\\n";
    for (double mult : multipliers)
    for (double minDelay : minMs)
    for (double stable : stableMs)
    for (int gap : gaps)
    {
        const Result x = run (src, gap, minDelay, stable, mult);
        std::cout << mult << '\\t' << minDelay << '\\t' << stable << '\\t' << (gap < 0 ? 0 : gap) << '\\t' << x.onsets << '\\t' << x.kicks << '\\t';
        for (size_t i = 0; i < x.onsetMs.size(); ++i) std::cout << (i ? ", " : "") << x.onsetMs[i];
        std::cout << '\\t';
        for (size_t i = 0; i < x.allHits.size(); ++i)
        {
            static const char* names[] = { "KICK", "SNARE", "TOMS", "HAT", "CYM" };
            std::cout << (i ? ", " : "") << x.allHits[i].first << ":" << names[x.allHits[i].second];
        }
        std::cout << '\\n';
    }
    return 0;
}
