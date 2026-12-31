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
struct Result { int onsets = 0, kicks = 0; std::vector<double> onsetMs, hitMs; std::vector<std::array<double, 14>> rows; std::vector<std::pair<double, int>> allHits; std::vector<pb::Separator::DebugDetectorSample> detectorTrace; };
Result run (const Wav& src, int gapMs, double secondGain, double secondOffsetMs, double sensitivity, double rearmMinMs, double rearmStableMs, double rearmMultiplier, double subtractionAmount)
{
    const int gap = gapMs < 0 ? 0 : (int)std::lround (gapMs * 0.001 * src.sampleRate);
    const size_t offsetSamples = (size_t) std::lround (secondOffsetMs * 0.001 * src.sampleRate);
    const size_t secondAt = gapMs < 0 ? src.left.size() : (size_t)gap + offsetSamples;
    const size_t total = src.left.size() + (gapMs < 0 ? 0 : secondAt) + (size_t)(0.25 * src.sampleRate);
    std::vector<float> l(total, 0.0f), r(total, 0.0f);
    for (size_t i = 0; i < src.left.size(); ++i) { l[i] += src.left[i]; r[i] += src.right[i]; }
    if (gapMs >= 0)
        for (size_t i = 0; i < src.left.size(); ++i) { l[secondAt + i] += (float) (secondGain * src.left[i]); r[secondAt + i] += (float) (secondGain * src.right[i]); }

    pb::Separator sep;
    sep.debugPreviousSubtractionAmount = subtractionAmount;
    sep.debugRearmMinMs = rearmMinMs;
    sep.debugRearmStableMs = rearmStableMs;
    sep.debugRearmMultiplier = rearmMultiplier;
    sep.prepare (src.sampleRate);
    pb::SepParams params;
    params.sensitivity = (float) sensitivity;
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
    result.detectorTrace = sep.debugDetector;
    return result;
}
}
int main (int argc, char** argv)
{
    if (argc < 2) { std::cout << "Uso: test_kick_rearm.exe \"ruta\\al\\kick.wav\"\\n"; return 2; }
    Wav src;
    if (!readWav (argv[1], src)) return 1;
    std::cout << std::fixed << std::setprecision (5);
    std::cout << "Comparacion de rasgos: golpe aislado vs segundo golpe al 85%, gap 42 ms.\\n";
    std::cout << "Rearme 1.5x / 8 ms / 2 ms. Sensibilidades 5, 8 y 10.\\n";
    const double sensitivities[] = { 5.0, 8.0, 10.0 };
    const double amounts[] = { 0.0, 0.25, 0.50, 0.65, 0.70, 0.75, 0.80, 0.85, 0.90 };
    auto printFeatures = [] (const char* label, const Result& r, size_t i)
    {
        if (i >= r.rows.size()) { std::cout << label << "\tNO DETECTADO\\n"; return; }
        const auto& d = r.rows[i];
        std::cout << label << "\t onset=" << r.onsetMs[i]
                  << "\t Pk=" << d[1] << "\t Pt=" << d[2] << "\t Ps=" << d[3]
                  << "\t centroid=" << d[4] << "\t lowShare=" << d[5]
                  << "\t airShare=" << d[6] << "\t Kick=" << d[7]
                  << "\t Snare=" << d[8] << "\t Tom=" << d[9]
                  << "\t RMS=" << d[12] << "\t f0=" << d[13] << "\\n";
    };
    for (double sens : sensitivities)
    {
        std::cout << "\\n=== SENSIBILIDAD " << sens << " ===\\n";
        std::cout << "Resta\\tOnsets aislado\\tOnsets doble\\tClase segundo\\n";
        for (double amount : amounts)
        {
            const Result isolated = run (src, -1, 1.0, 0.0, sens, 8.0, 2.0, 1.5, amount);
            const Result test = run (src, 42, 0.85, 0.0, sens, 8.0, 2.0, 1.5, amount);
            std::cout << amount << "\\t" << isolated.rows.size() << "\\t" << test.rows.size() << "\\t";
            if (test.allHits.size() > 1)
            {
                const int cls = test.allHits[1].second;
                const char* name = cls == pb::Kick ? "KICK" : cls == pb::Snare ? "SNARE" : cls == pb::Toms ? "TOMS" : cls == pb::Hat ? "HAT" : "CYM";
                std::cout << name;
            }
            else std::cout << "SIN SEGUNDO HIT";
            std::cout << "\\n";
            printFeatures("  AISLADO", isolated, 0);
            printFeatures("  EVENTO 2", test, 1);
        }
    }
    return 0;
}
