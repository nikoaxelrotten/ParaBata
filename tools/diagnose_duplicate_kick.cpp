#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <string>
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

bool readWav (const std::string& path, Wav& w, std::string& error)
{
    std::ifstream f (path, std::ios::binary);
    if (! f) { error = "No se pudo abrir el archivo."; return false; }
    std::vector<uint8_t> b ((std::istreambuf_iterator<char> (f)), {});
    if (b.size() < 44 || std::memcmp (b.data(), "RIFF", 4) != 0 || std::memcmp (b.data() + 8, "WAVE", 4) != 0)
    { error = "El archivo no parece ser un WAV RIFF valido."; return false; }

    uint16_t format = 0, channels = 0, bits = 0, blockAlign = 0;
    uint32_t sampleRate = 0;
    size_t dataStart = 0, dataSize = 0;
    for (size_t p = 12; p + 8 <= b.size();)
    {
        const uint32_t size = u32 (b, p + 4);
        const size_t body = p + 8;
        if (body + size > b.size()) break;
        if (std::memcmp (b.data() + p, "fmt ", 4) == 0 && size >= 16)
        {
            format = u16 (b, body);
            channels = u16 (b, body + 2);
            sampleRate = u32 (b, body + 4);
            blockAlign = u16 (b, body + 12);
            bits = u16 (b, body + 14);
            if (format == 0xfffe && size >= 40) format = u16 (b, body + 24);
        }
        else if (std::memcmp (b.data() + p, "data", 4) == 0)
        {
            dataStart = body;
            dataSize = size;
        }
        p = body + size + (size & 1u);
    }
    if ((format != 1 && format != 3) || channels == 0 || sampleRate == 0 || blockAlign == 0 || dataSize == 0)
    { error = "Formato WAV no soportado o faltan chunks fmt/data (se admite PCM o float)."; return false; }
    if (! ((format == 1 && (bits == 16 || bits == 24 || bits == 32)) || (format == 3 && bits == 32)))
    { error = "Profundidad no soportada: se admite PCM 16/24/32-bit o float 32-bit."; return false; }

    const size_t frames = dataSize / blockAlign;
    w.sampleRate = sampleRate;
    w.channels = channels;
    w.left.resize (frames);
    w.right.resize (frames);
    const int bytesPerSample = bits / 8;
    auto decode = [&] (size_t p) -> float
    {
        if (format == 3)
        {
            float v;
            std::memcpy (&v, b.data() + p, sizeof (v));
            return std::isfinite (v) ? v : 0.0f;
        }
        if (bits == 16) return (float) (int16_t) u16 (b, p) / 32768.0f;
        if (bits == 24)
        {
            int32_t v = (int32_t) ((uint32_t) b[p] | (uint32_t) b[p + 1] << 8 | (uint32_t) b[p + 2] << 16);
            if (v & 0x800000) v |= (int32_t) 0xff000000;
            return (float) v / 8388608.0f;
        }
        return (float) (int32_t) u32 (b, p) / 2147483648.0f;
    };
    for (size_t i = 0; i < frames; ++i)
    {
        const size_t p = dataStart + i * blockAlign;
        w.left[i] = decode (p);
        w.right[i] = channels > 1 ? decode (p + bytesPerSample) : w.left[i];
    }
    return true;
}
const char* stemName (int c)
{
    static const char* names[] = { "KICK", "SNARE", "TOMS", "HI-HAT", "CYMBALS", "OTHER" };
    return c >= 0 && c < 6 ? names[c] : "UNKNOWN";
}
}

int main (int argc, char** argv)
{
    if (argc < 2)
    {
        std::cout << "Uso: diagnose_duplicate_kick.exe \"C:\\ruta\\al\\audio.wav\" [sensitivity 0-10]\n";
        return 2;
    }
    Wav wav;
    std::string error;
    if (! readWav (argv[1], wav, error))
    {
        std::cerr << "ERROR: " << error << "\n";
        return 1;
    }

    pb::SepParams params;
    if (argc >= 3) params.sensitivity = (float) std::clamp (std::stod (argv[2]), 0.0, 10.0);
    pb::Separator sep;
    sep.prepare (wav.sampleRate);

    constexpr int block = 512;
    std::array<float, block> outL[pb::kStems], outR[pb::kStems];
    float* outLp[pb::kStems];
    float* outRp[pb::kStems];
    for (int c = 0; c < pb::kStems; ++c) { outLp[c] = outL[c].data(); outRp[c] = outR[c].data(); }

    std::vector<std::array<double, 14>> classifications;
    std::array<int, pb::kHitStems> hitCounts {};
    std::vector<std::pair<int64_t, int>> hitEvents;
    pb::Hit hits[pb::Separator::kMaxHits];
    int64_t absoluteSample = 0;
    for (size_t start = 0; start < wav.left.size(); start += block)
    {
        const int n = (int) std::min<size_t> (block, wav.left.size() - start);
        int numHits = 0;
        sep.process (wav.left.data() + start, wav.right.data() + start, n,
                     outLp, outRp, params, hits, numHits);
        for (int h = 0; h < numHits; ++h)
        {
            const int64_t at = absoluteSample + hits[h].offset;
            hitEvents.push_back ({ at, hits[h].cls });
            if (hits[h].cls >= 0 && hits[h].cls < pb::kHitStems) ++hitCounts[(size_t) hits[h].cls];
        }
        absoluteSample += n;
    }
    classifications = sep.debug;

    std::cout << std::fixed << std::setprecision (3);
    std::cout << "Archivo: " << argv[1] << "\n";
    std::cout << "Sample rate: " << wav.sampleRate << " Hz | canales: " << wav.channels
              << " | muestras: " << wav.left.size() << " | duracion: "
              << (1000.0 * wav.left.size() / wav.sampleRate) << " ms\n";
    std::cout << "FFT: " << (int) (classifications.empty() ? 0 : 0)
              << " | latencia del detector: " << sep.latency() << " muestras\n\n";

    std::cout << "CLASIFICACIONES (una fila por onset que llego a classify):\n";
    std::cout << "onset(ms)\tPk/max\tPt/max\tPs/max\tlowShare\tKick\tSnare\tToms\tHat\tCym\tRMS\tf0(Hz)\n";
    for (const auto& d : classifications)
        std::cout << (1000.0 * d[0] / wav.sampleRate) << '\t' << d[1] << '\t' << d[2] << '\t' << d[3]
                  << '\t' << d[5] << '\t' << d[7] << '\t' << d[8] << '\t' << d[9] << '\t'
                  << d[10] << '\t' << d[11] << '\t' << d[12] << '\t' << d[13] << '\n';

    std::cout << "\nDISPAROS EMITIDOS:\n";
    for (const auto& e : hitEvents)
        std::cout << (1000.0 * e.first / wav.sampleRate) << " ms  " << stemName (e.second) << "\n";

    std::cout << "\nRESUMEN:\n";
    std::cout << "Onsets clasificados: " << classifications.size() << "\n";
    for (int c = 0; c < pb::kHitStems; ++c)
        std::cout << stemName (c) << ": " << hitCounts[(size_t) c] << " disparo(s)\n";
    return 0;
}
