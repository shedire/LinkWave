// Определение BPM и тональности. Чистый C++, без зависимостей.
#pragma once
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <locale>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

namespace analysis
{
constexpr double kPi = 3.14159265358979323846;

inline void fft (std::vector<std::complex<double>>& a)
{
    const size_t n = a.size();            // степень двойки
    for (size_t i = 1, j = 0; i < n; ++i)
    {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap (a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1)
    {
        const double ang = -2.0 * kPi / (double) len;
        const std::complex<double> step (std::cos (ang), std::sin (ang));
        for (size_t i = 0; i < n; i += len)
        {
            std::complex<double> w (1.0, 0.0);
            for (size_t k = 0; k < len / 2; ++k)
            {
                const auto u = a[i + k], v = a[i + k + len / 2] * w;
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
                w *= step;
            }
        }
    }
}

inline std::vector<double> magnitudes (const std::vector<float>& x, size_t start, size_t size)
{
    std::vector<std::complex<double>> buf (size);
    for (size_t i = 0; i < size; ++i)
        buf[i] = x[start + i] * (0.5 - 0.5 * std::cos (2.0 * kPi * (double) i / (double) size));
    fft (buf);
    std::vector<double> m (size / 2);
    for (size_t i = 0; i < m.size(); ++i) m[i] = std::abs (buf[i]);
    return m;
}

// BPM: огибающая атак (spectral flux) + автокорреляция. 0 = не определено.
inline double detectBpm (const std::vector<float>& x, double sr)
{
    const size_t size = 1024, hop = 256;
    if (x.size() < (size_t) (sr * 5.0)) return 0.0;

    std::vector<double> env, prev (size / 2, 0.0);
    for (size_t s = 0; s + size <= x.size(); s += hop)
    {
        auto m = magnitudes (x, s, size);
        double flux = 0.0;
        for (size_t i = 0; i < m.size(); ++i)
        {
            const double v = std::log1p (10.0 * m[i]);
            flux += std::max (0.0, v - prev[i]);
            prev[i] = v;
        }
        env.push_back (flux);
    }

    // вычитаем локальное среднее, оставляем только пики
    const int n = (int) env.size(), w = 32;
    std::vector<double> sum (n + 1, 0.0), o (n, 0.0);
    for (int i = 0; i < n; ++i) sum[i + 1] = sum[i] + env[i];
    for (int i = 0; i < n; ++i)
    {
        const int a = std::max (0, i - w), b = std::min (n, i + w + 1);
        o[i] = std::max (0.0, env[i] - (sum[b] - sum[a]) / (b - a));
    }

    const double fps = sr / (double) hop;
    const int maxLag = std::min (n - 1, (int) (fps * 8.0) + 2);
    std::vector<double> ac (maxLag + 1, 0.0);
    for (int lag = 1; lag <= maxLag; ++lag)
    {
        double s = 0.0;
        for (int i = lag; i < n; ++i) s += o[i] * o[i - lag];
        ac[lag] = s / (n - lag);
    }

    auto at = [&] (double lag)
    {
        const int i = (int) lag;
        if (i < 1 || i + 1 > maxLag) return 0.0;
        return ac[i] + (lag - i) * (ac[i + 1] - ac[i]);
    };

    double best = 0.0, bestScore = 0.0;
    for (double bpm = 70.0; bpm <= 180.0; bpm += 0.05)
    {
        const double lag = fps * 60.0 / bpm;
        const double comb = at (lag) + at (2 * lag) + at (4 * lag) + at (8 * lag)
                            + 0.5 * at (lag / 2);
        const double d = std::log2 (bpm / 130.0);         // мягкий приоритет к ~130
        const double score = comb * std::exp (-0.5 * d * d / (0.8 * 0.8));
        if (score > bestScore) { bestScore = score; best = bpm; }
    }
    return best;
}

struct Key
{
    int root = -1;        // 0 = C ... 11 = B, -1 = не определено
    bool minor = false;
    double cents = 0.0;   // отклонение строя от A = 440 Гц
    double margin = 0.0;  // отрыв от второго варианта (уверенность)
};

// Тональность: хромаграмма по спектральным пикам + профили Крумхансла.
inline Key detectKey (const std::vector<float>& x, double sr)
{
    const size_t size = 8192, hop = 4096;
    struct Peak { double midi, weight; };
    std::vector<Peak> peaks;
    double tx = 0.0, ty = 0.0;

    for (size_t s = 0; s + size <= x.size(); s += hop)
    {
        auto m = magnitudes (x, s, size);
        const double top = *std::max_element (m.begin(), m.end());
        if (top < 1.0) continue;                           // тишина
        for (size_t i = 2; i + 1 < m.size(); ++i)
        {
            if (m[i] <= m[i - 1] || m[i] < m[i + 1] || m[i] < 0.05 * top) continue;
            const double a = std::log (m[i - 1] + 1e-12), b = std::log (m[i] + 1e-12),
                         c = std::log (m[i + 1] + 1e-12);
            const double den = a - 2 * b + c;
            const double shift = den != 0.0 ? 0.5 * (a - c) / den : 0.0;
            const double f = (i + shift) * sr / (double) size;
            if (f < 55.0 || f > 2000.0) continue;
            const double midi = 69.0 + 12.0 * std::log2 (f / 440.0);
            const double weight = std::sqrt (m[i] / top);
            peaks.push_back ({ midi, weight });
            const double ph = 2.0 * kPi * (midi - std::floor (midi));
            tx += weight * std::cos (ph);
            ty += weight * std::sin (ph);
        }
    }

    Key result;
    if (peaks.empty()) return result;
    const double tune = std::atan2 (ty, tx) / (2.0 * kPi);   // в полутонах
    result.cents = tune * 100.0;

    double chroma[12] = {};
    for (const auto& p : peaks)
    {
        const long note = std::lround (p.midi - tune);
        chroma[((note % 12) + 12) % 12] += p.weight;
    }

    const double major[12] = { 6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88 };
    const double minor[12] = { 6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17 };

    double best = -2.0, second = -2.0;
    for (int mode = 0; mode < 2; ++mode)
        for (int root = 0; root < 12; ++root)
        {
            const double* prof = mode ? minor : major;
            double mc = 0, mp = 0;
            for (int i = 0; i < 12; ++i) { mc += chroma[i] / 12.0; mp += prof[i] / 12.0; }
            double num = 0, dc = 0, dp = 0;
            for (int i = 0; i < 12; ++i)
            {
                const double c = chroma[(root + i) % 12] - mc, p = prof[i] - mp;
                num += c * p; dc += c * c; dp += p * p;
            }
            const double r = num / std::sqrt (dc * dp + 1e-12);
            if (r > best) { second = best; best = r; result.root = root; result.minor = mode == 1; }
            else if (r > second) second = r;
        }
    result.margin = best - second;
    return result;
}

// BPM и тональность из названия видео. 0 / -1 = в названии не указано.
struct TitleInfo { double bpm = 0.0; int root = -1; bool minor = false; };

// Дробный BPM ("118.135" или "118,135") независимо от региональных настроек Windows
inline double toNumber (std::string text)
{
    std::replace (text.begin(), text.end(), ',', '.');
    std::istringstream in (text);
    in.imbue (std::locale::classic());
    double v = 0.0;
    in >> v;
    return v;
}

inline TitleInfo parseTitle (const std::string& t)
{
    TitleInfo info;
    std::smatch m;

    static const std::regex bpmAfter ("(^|[^0-9])([0-9]{2,3}([.,][0-9]{1,3})?) ?[Bb][Pp][Mm]");
    static const std::regex bpmBefore ("[Bb][Pp][Mm] ?[-:=]? ?([0-9]{2,3}([.,][0-9]{1,3})?)([^0-9]|$)");
    if (std::regex_search (t, m, bpmAfter))       info.bpm = toNumber (m[2].str());
    else if (std::regex_search (t, m, bpmBefore)) info.bpm = toNumber (m[1].str());
    if (info.bpm < 50 || info.bpm > 220) info.bpm = 0.0;

    // "C# minor", "A min", "Fmaj"  или коротко: "F#m", "Am"
    static const std::regex full ("(^|[^A-Za-z])([A-G])(#|b)? ?(minor|Minor|MINOR|min|Min|MIN|major|Major|MAJOR|maj|Maj|MAJ)($|[^A-Za-z])");
    static const std::regex brief ("(^|[^A-Za-z'])([A-G])(#|b)?(m)($|[^A-Za-z'])");
    bool found = std::regex_search (t, m, full);
    if (! found && std::regex_search (t, m, brief))
        found = ! (m[2].str() == "A" && m[3].str().empty()
                   && (m.prefix().str() + m[1].str()).find ("I ") != std::string::npos);   // "I Am"
    if (found)
    {
        const int base[7] = { 9, 11, 0, 2, 4, 5, 7 };   // A B C D E F G
        int root = base[m[2].str()[0] - 'A'];
        if (m[3].str() == "#") root += 1;
        if (m[3].str() == "b") root += 11;
        const auto mode = m[4].str();
        info.root = root % 12;
        info.minor = mode == "m" || mode[1] == 'i' || mode[1] == 'I';
    }
    return info;
}

// Название важнее; из описания берём только строки со словами BPM / KEY / тональность,
// чтобы случайное "Am" в тексте не принять за тональность.
inline TitleInfo parseInfo (const std::string& title, const std::string& description)
{
    TitleInfo info = parseTitle (title);
    static const std::regex marker ("[Bb][Pp][Mm]|[Kk][Ee][Yy]|KEY|[Тт]ональность|ТОНАЛЬНОСТЬ");

    size_t pos = 0;
    while (pos < description.size())
    {
        auto end = description.find ('\n', pos);
        if (end == std::string::npos) end = description.size();
        const auto line = description.substr (pos, std::min<size_t> (end - pos, 300));
        pos = end + 1;
        if (! std::regex_search (line, marker)) continue;

        const auto found = parseTitle (line);
        if (info.bpm <= 0 && found.bpm > 0) info.bpm = found.bpm;
        if (info.root < 0 && found.root >= 0) { info.root = found.root; info.minor = found.minor; }
    }
    return info;
}
} // namespace analysis
