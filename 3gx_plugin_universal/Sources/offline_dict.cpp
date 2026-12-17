#include "offline_dict.hpp"

#ifdef __3DS__
#include <3ds.h>
#include "csvc.h"
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <new>
#include <unordered_set>
#include <zlib.h>

namespace OfflineDict {

namespace {

static inline uint16_t RdU16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t RdU32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static std::vector<uint32_t> Utf8ToCps(const std::string &s) {
    std::vector<uint32_t> cps;
    size_t i = 0, n = s.size();
    while (i < n) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x80) { cps.push_back(c); ++i; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
            cps.push_back(((uint32_t)(c & 0x1F) << 6) | ((uint8_t)s[i + 1] & 0x3F));
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
            cps.push_back(((uint32_t)(c & 0x0F) << 12) | (((uint8_t)s[i + 1] & 0x3F) << 6) | ((uint8_t)s[i + 2] & 0x3F));
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            cps.push_back(((uint32_t)(c & 0x07) << 18) | (((uint8_t)s[i + 1] & 0x3F) << 12) | (((uint8_t)s[i + 2] & 0x3F) << 6) | ((uint8_t)s[i + 3] & 0x3F));
            i += 4;
        } else { cps.push_back('?'); ++i; }
    }
    return cps;
}

static std::string CpsToUtf8(const std::vector<uint32_t> &cps, size_t start, size_t count) {
    std::string out;
    size_t end = std::min(cps.size(), start + count);
    for (size_t i = start; i < end; ++i) {
        uint32_t cp = cps[i];
        if (cp < 0x80) out.push_back((char)cp);
        else if (cp < 0x800) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

static bool IsKanji(uint32_t cp) {
    return (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF) || cp == 0x3005;
}

static bool IsJapaneseChar(uint32_t cp) {
    return IsKanji(cp) || (cp >= 0x3041 && cp <= 0x3096) || (cp >= 0x30A1 && cp <= 0x30FA) || cp == 0x30FC;
}

static bool EndsWith(const std::string &s, const char *suf) {
    size_t sl = std::strlen(suf);
    return s.size() >= sl && s.compare(s.size() - sl, sl, suf) == 0;
}

static std::string ReplaceSuffix(const std::string &s, const char *from, const char *to) {
    size_t fl = std::strlen(from);
    return s.substr(0, s.size() - fl) + to;
}

enum PosMask : uint32_t {
    POS_V1     = 1u << 0,
    POS_V5U    = 1u << 1,
    POS_V5K    = 1u << 2,
    POS_V5K_S  = 1u << 3,
    POS_V5G    = 1u << 4,
    POS_V5S    = 1u << 5,
    POS_V5T    = 1u << 6,
    POS_V5N    = 1u << 7,
    POS_V5B    = 1u << 8,
    POS_V5M    = 1u << 9,
    POS_V5R    = 1u << 10,
    POS_VK     = 1u << 11,
    POS_VS     = 1u << 12,
    POS_VS_I   = 1u << 13,
    POS_ADJ_I  = 1u << 14,
    POS_ADJ_NA = 1u << 15,
    POS_EXP    = 1u << 16,
    POS_V_TE   = 1u << 17,
    POS_V_DE   = 1u << 18,
    POS_V5_ALL = POS_V5U | POS_V5K | POS_V5K_S | POS_V5G | POS_V5S | POS_V5T |
                 POS_V5N | POS_V5B | POS_V5M | POS_V5R,
    POS_ANY    = 0xFFFFFFFFu
};

struct DeinflectRule {
    const char *kanaIn;
    const char *kanaOut;
    const char *reason;
    uint32_t reqMask;
    uint32_t outMask;
};

static const DeinflectRule kRules[] = {
    // Auxiliary chains (-te / -de attachments)
    {"ても", "て", "even if (-temo)", POS_ANY, POS_V_TE},
    {"でも", "で", "even if (-temo)", POS_ANY, POS_V_DE},
    {"ては", "て", "-te wa", POS_ANY, POS_V_TE},
    {"では", "で", "-de wa", POS_ANY, POS_V_DE},
    {"なくても", "ない", "even if (-temo)", POS_ANY, POS_ADJ_I},
    {"くても", "い", "even if (-temo)", POS_ANY, POS_ADJ_I},

    {"てくれる", "て", "-te kureru", POS_ANY, POS_V_TE},
    {"てくれた", "て", "-te kureru, past", POS_ANY, POS_V_TE},
    {"てくれない", "て", "-te kureru, negative", POS_ANY, POS_V_TE},
    {"てくれ", "て", "-te kureru, imperative", POS_ANY, POS_V_TE},
    {"ておくれ", "て", "-te kureru, polite imperative", POS_ANY, POS_V_TE},
    {"でくれる", "で", "-te kureru", POS_ANY, POS_V_DE},
    {"でくれた", "で", "-te kureru, past", POS_ANY, POS_V_DE},
    {"でくれない", "で", "-te kureru, negative", POS_ANY, POS_V_DE},
    {"でくれ", "で", "-te kureru, imperative", POS_ANY, POS_V_DE},
    {"でおくれ", "で", "-te kureru, polite imperative", POS_ANY, POS_V_DE},

    {"ている", "て", "continuous", POS_ANY, POS_V_TE},
    {"ていた", "て", "continuous, past", POS_ANY, POS_V_TE},
    {"ていない", "て", "continuous, negative", POS_ANY, POS_V_TE},
    {"ていなかった", "て", "continuous, negative past", POS_ANY, POS_V_TE},
    {"ています", "て", "continuous, polite", POS_ANY, POS_V_TE},
    {"ていました", "て", "continuous, polite past", POS_ANY, POS_V_TE},
    {"ていません", "て", "continuous, polite negative", POS_ANY, POS_V_TE},
    {"ておる", "て", "continuous (humble)", POS_ANY, POS_V_TE},
    {"ており", "て", "continuous (humble)", POS_ANY, POS_V_TE},
    {"ております", "て", "continuous (humble), polite", POS_ANY, POS_V_TE},
    {"ておりました", "て", "continuous (humble), polite past", POS_ANY, POS_V_TE},
    {"ておりません", "て", "continuous (humble), polite negative", POS_ANY, POS_V_TE},
    {"てる", "て", "continuous", POS_ANY, POS_V_TE},
    {"てた", "て", "continuous, past", POS_ANY, POS_V_TE},
    {"てない", "て", "continuous, negative", POS_ANY, POS_V_TE},
    {"てなかった", "て", "continuous, negative past", POS_ANY, POS_V_TE},
    {"でいる", "で", "continuous", POS_ANY, POS_V_DE},
    {"でいた", "で", "continuous, past", POS_ANY, POS_V_DE},
    {"でいない", "で", "continuous, negative", POS_ANY, POS_V_DE},
    {"でいなかった", "で", "continuous, negative past", POS_ANY, POS_V_DE},
    {"でいます", "で", "continuous, polite", POS_ANY, POS_V_DE},
    {"でいました", "で", "continuous, polite past", POS_ANY, POS_V_DE},
    {"でおる", "で", "continuous (humble)", POS_ANY, POS_V_DE},
    {"でおり", "で", "continuous (humble)", POS_ANY, POS_V_DE},
    {"でおります", "で", "continuous (humble), polite", POS_ANY, POS_V_DE},
    {"でおりました", "で", "continuous (humble), polite past", POS_ANY, POS_V_DE},
    {"でる", "で", "continuous", POS_ANY, POS_V_DE},
    {"でた", "で", "continuous, past", POS_ANY, POS_V_DE},
    {"でない", "で", "continuous, negative", POS_ANY, POS_V_DE},
    {"でなかった", "で", "continuous, negative past", POS_ANY, POS_V_DE},

    {"てくださる", "て", "-te kudasaru", POS_ANY, POS_V_TE},
    {"てくださり", "て", "-te kudasaru", POS_ANY, POS_V_TE},
    {"てくださった", "て", "-te kudasaru, past", POS_ANY, POS_V_TE},
    {"てください", "て", "polite request (-te kudasai)", POS_ANY, POS_V_TE},
    {"でくださる", "で", "-te kudasaru", POS_ANY, POS_V_DE},
    {"でくださり", "で", "-te kudasaru", POS_ANY, POS_V_DE},
    {"でくださった", "で", "-te kudasaru, past", POS_ANY, POS_V_DE},
    {"でください", "で", "polite request (-te kudasai)", POS_ANY, POS_V_DE},

    {"ていく", "て", "-te iku", POS_ANY, POS_V_TE},
    {"ていった", "て", "-te iku, past", POS_ANY, POS_V_TE},
    {"ていかない", "て", "-te iku, negative", POS_ANY, POS_V_TE},
    {"てく", "て", "-te iku", POS_ANY, POS_V_TE},
    {"てった", "て", "-te iku, past", POS_ANY, POS_V_TE},
    {"でいく", "で", "-te iku", POS_ANY, POS_V_DE},
    {"でいった", "で", "-te iku, past", POS_ANY, POS_V_DE},
    {"でく", "で", "-te iku", POS_ANY, POS_V_DE},

    {"てくる", "て", "-te kuru", POS_ANY, POS_V_TE},
    {"てきた", "て", "-te kuru, past", POS_ANY, POS_V_TE},
    {"てこない", "て", "-te kuru, negative", POS_ANY, POS_V_TE},
    {"でくる", "で", "-te kuru", POS_ANY, POS_V_DE},
    {"できた", "で", "-te kuru, past", POS_ANY, POS_V_DE},

    {"てしまう", "て", "completion (-te shimau)", POS_ANY, POS_V_TE},
    {"てしまった", "て", "completion (-te shimau), past", POS_ANY, POS_V_TE},
    {"ちゃう", "て", "completion (-te shimau)", POS_ANY, POS_V_TE},
    {"ちゃった", "て", "completion (-te shimau), past", POS_ANY, POS_V_TE},
    {"でしまう", "で", "completion (-te shimau)", POS_ANY, POS_V_DE},
    {"でしまった", "で", "completion (-te shimau), past", POS_ANY, POS_V_DE},
    {"じゃう", "で", "completion (-te shimau)", POS_ANY, POS_V_DE},
    {"じゃった", "で", "completion (-te shimau), past", POS_ANY, POS_V_DE},

    {"ておく", "て", "preparatory (-te oku)", POS_ANY, POS_V_TE},
    {"ておいた", "て", "preparatory (-te oku), past", POS_ANY, POS_V_TE},
    {"とく", "て", "preparatory (-te oku)", POS_ANY, POS_V_TE},
    {"といた", "て", "preparatory (-te oku), past", POS_ANY, POS_V_TE},
    {"でおく", "で", "preparatory (-te oku)", POS_ANY, POS_V_DE},
    {"どく", "で", "preparatory (-te oku)", POS_ANY, POS_V_DE},

    {"てみる", "て", "-te miru", POS_ANY, POS_V_TE},
    {"てみた", "て", "-te miru, past", POS_ANY, POS_V_TE},
    {"てみない", "て", "-te miru, negative", POS_ANY, POS_V_TE},
    {"でみる", "で", "-te miru", POS_ANY, POS_V_DE},
    {"でみた", "で", "-te miru, past", POS_ANY, POS_V_DE},

    {"てあげる", "て", "-te ageru", POS_ANY, POS_V_TE},
    {"てあげた", "て", "-te ageru, past", POS_ANY, POS_V_TE},
    {"であげる", "で", "-te ageru", POS_ANY, POS_V_DE},
    {"であげた", "で", "-te ageru, past", POS_ANY, POS_V_DE},

    {"てもらう", "て", "-te morau", POS_ANY, POS_V_TE},
    {"てもらった", "て", "-te morau, past", POS_ANY, POS_V_TE},
    {"でもらう", "で", "-te morau", POS_ANY, POS_V_DE},
    {"でもらった", "で", "-te morau, past", POS_ANY, POS_V_DE},

    {"てほしい", "て", "desiderative", POS_ANY, POS_V_TE},
    {"てほしかった", "て", "desiderative, past", POS_ANY, POS_V_TE},
    {"でほしい", "で", "desiderative", POS_ANY, POS_V_DE},

    // Te-form / De-form to base
    {"して", "す", "te-form", POS_V_TE, POS_V5S},
    {"して", "", "suru, te-form", POS_V_TE, POS_VS},
    {"いて", "く", "te-form", POS_V_TE, POS_V5K},
    {"いで", "ぐ", "te-form", POS_V_DE, POS_V5G},
    {"って", "う", "te-form", POS_V_TE, POS_V5U},
    {"って", "つ", "te-form", POS_V_TE, POS_V5T},
    {"って", "る", "te-form", POS_V_TE, POS_V5R},
    {"って", "く", "te-form", POS_V_TE, POS_V5K_S},
    {"んで", "む", "te-form", POS_V_DE, POS_V5M},
    {"んで", "ぶ", "te-form", POS_V_DE, POS_V5B},
    {"んで", "ぬ", "te-form", POS_V_DE, POS_V5N},
    {"て", "る", "te-form", POS_V_TE, POS_V1},
    {"くて", "い", "te-form", POS_V_TE, POS_ADJ_I},

    // Past / Ta-form to base
    {"した", "す", "past", POS_ANY, POS_V5S},
    {"した", "", "suru, past", POS_ANY, POS_VS},
    {"いた", "く", "past", POS_ANY, POS_V5K},
    {"いだ", "ぐ", "past", POS_ANY, POS_V5G},
    {"った", "う", "past", POS_ANY, POS_V5U},
    {"った", "つ", "past", POS_ANY, POS_V5T},
    {"った", "る", "past", POS_ANY, POS_V5R},
    {"った", "く", "past", POS_ANY, POS_V5K_S},
    {"んだ", "む", "past", POS_ANY, POS_V5M},
    {"んだ", "ぶ", "past", POS_ANY, POS_V5B},
    {"んだ", "ぬ", "past", POS_ANY, POS_V5N},
    {"た", "る", "past", POS_ANY, POS_V1},
    {"かった", "い", "past", POS_ANY, POS_ADJ_I},

    // Standalone irregular Suru verb forms (maps to 'する' with POS_VS_I)
    {"しても", "する", "te-form, even if (-temo)", POS_ANY, POS_VS_I},
    {"しなくても", "する", "negative, even if (-temo)", POS_ANY, POS_VS_I},
    {"して", "する", "te-form", POS_ANY, POS_VS_I},
    {"した", "する", "past", POS_ANY, POS_VS_I},
    {"しない", "する", "negative", POS_ANY, POS_VS_I},
    {"しなかった", "する", "negative past", POS_ANY, POS_VS_I},
    {"します", "する", "polite", POS_ANY, POS_VS_I},
    {"しました", "する", "polite past", POS_ANY, POS_VS_I},
    {"しません", "する", "polite negative", POS_ANY, POS_VS_I},
    {"しませんでした", "する", "polite neg past", POS_ANY, POS_VS_I},
    {"しよう", "する", "volitional", POS_ANY, POS_VS_I},
    {"すれば", "する", "conditional (-eba)", POS_ANY, POS_VS_I},
    {"したら", "する", "conditional (-tara)", POS_ANY, POS_VS_I},
    {"しろ", "する", "imperative", POS_ANY, POS_VS_I},
    {"せよ", "する", "imperative", POS_ANY, POS_VS_I},
    {"される", "する", "passive", POS_ANY, POS_VS_I},
    {"された", "する", "passive past", POS_ANY, POS_VS_I},
    {"されない", "する", "passive negative", POS_ANY, POS_VS_I},
    {"されなかった", "する", "passive neg past", POS_ANY, POS_VS_I},
    {"させる", "する", "causative", POS_ANY, POS_VS_I},
    {"させた", "する", "causative past", POS_ANY, POS_VS_I},
    {"させない", "する", "causative negative", POS_ANY, POS_VS_I},
    {"させられる", "する", "causative-passive", POS_ANY, POS_VS_I},
    {"させられた", "する", "causative-passive past", POS_ANY, POS_VS_I},
    {"したい", "する", "desiderative (-tai)", POS_ANY, POS_VS_I},
    {"したかった", "する", "desiderative past", POS_ANY, POS_VS_I},
    {"したくない", "する", "desiderative neg", POS_ANY, POS_VS_I},
    {"しそう", "する", "seeming (-sou)", POS_ANY, POS_VS_I},
    {"しすぎる", "する", "excessive (-sugiru)", POS_ANY, POS_VS_I},
    {"しすぎた", "する", "excessive past", POS_ANY, POS_VS_I},

    // Suru verb forms (root noun marked with POS_VS)
    {"しても", "", "suru, te-form, even if (-temo)", POS_ANY, POS_VS},
    {"しなくても", "", "suru, negative, even if (-temo)", POS_ANY, POS_VS},
    {"する", "", "suru", POS_ANY, POS_VS},
    {"しない", "", "suru, negative", POS_ANY, POS_VS},
    {"しなかった", "", "suru, negative past", POS_ANY, POS_VS},
    {"します", "", "suru, polite", POS_ANY, POS_VS},
    {"しました", "", "suru, polite past", POS_ANY, POS_VS},
    {"しません", "", "suru, polite negative", POS_ANY, POS_VS},
    {"しませんでした", "", "suru, polite neg past", POS_ANY, POS_VS},
    {"しよう", "", "suru, volitional", POS_ANY, POS_VS},
    {"すれば", "", "suru, conditional (-eba)", POS_ANY, POS_VS},
    {"したら", "", "suru, conditional (-tara)", POS_ANY, POS_VS},
    {"しろ", "", "suru, imperative", POS_ANY, POS_VS},
    {"せよ", "", "suru, imperative", POS_ANY, POS_VS},
    {"できる", "", "suru, potential", POS_ANY, POS_VS},
    {"できた", "", "suru, potential past", POS_ANY, POS_VS},
    {"できない", "", "suru, potential negative", POS_ANY, POS_VS},
    {"できなかった", "", "suru, potential neg past", POS_ANY, POS_VS},
    {"できます", "", "suru, potential polite", POS_ANY, POS_VS},
    {"できました", "", "suru, potential polite past", POS_ANY, POS_VS},
    {"できません", "", "suru, potential polite neg", POS_ANY, POS_VS},
    {"される", "", "suru, passive", POS_ANY, POS_VS},
    {"された", "", "suru, passive past", POS_ANY, POS_VS},
    {"されない", "", "suru, passive negative", POS_ANY, POS_VS},
    {"されなかった", "", "suru, passive neg past", POS_ANY, POS_VS},
    {"されます", "", "suru, passive polite", POS_ANY, POS_VS},
    {"されました", "", "suru, passive polite past", POS_ANY, POS_VS},
    {"させる", "", "suru, causative", POS_ANY, POS_VS},
    {"させた", "", "suru, causative past", POS_ANY, POS_VS},
    {"させない", "", "suru, causative negative", POS_ANY, POS_VS},
    {"させられる", "", "suru, causative-passive", POS_ANY, POS_VS},
    {"させられた", "", "suru, causative-passive past", POS_ANY, POS_VS},
    {"したい", "", "suru, desiderative (-tai)", POS_ANY, POS_VS},
    {"したかった", "", "suru, desiderative past", POS_ANY, POS_VS},
    {"したくない", "", "suru, desiderative neg", POS_ANY, POS_VS},
    {"しそう", "", "suru, seeming (-sou)", POS_ANY, POS_VS},
    {"しすぎる", "", "suru, excessive (-sugiru)", POS_ANY, POS_VS},
    {"しすぎた", "", "suru, excessive past", POS_ANY, POS_VS},

    // Negative forms
    {"さない", "す", "negative", POS_ANY, POS_V5S},
    {"さなかった", "す", "negative past", POS_ANY, POS_V5S},
    {"かない", "く", "negative", POS_ANY, POS_V5K},
    {"かなかった", "く", "negative past", POS_ANY, POS_V5K},
    {"がない", "ぐ", "negative", POS_ANY, POS_V5G},
    {"がなかった", "ぐ", "negative past", POS_ANY, POS_V5G},
    {"たない", "つ", "negative", POS_ANY, POS_V5T},
    {"たなかった", "つ", "negative past", POS_ANY, POS_V5T},
    {"わない", "う", "negative", POS_ANY, POS_V5U},
    {"わなかった", "う", "negative past", POS_ANY, POS_V5U},
    {"らない", "る", "negative", POS_ANY, POS_V5R},
    {"らなかった", "る", "negative past", POS_ANY, POS_V5R},
    {"まない", "む", "negative", POS_ANY, POS_V5M},
    {"まなかった", "む", "negative past", POS_ANY, POS_V5M},
    {"ばない", "ぶ", "negative", POS_ANY, POS_V5B},
    {"ばなかった", "ぶ", "negative past", POS_ANY, POS_V5B},
    {"ない", "る", "negative", POS_ANY, POS_V1},
    {"なかった", "る", "negative past", POS_ANY, POS_V1},
    {"くない", "い", "negative", POS_ANY, POS_ADJ_I},
    {"くなかった", "い", "negative past", POS_ANY, POS_ADJ_I},
    {"ず", "る", "negative (-zu)", POS_ANY, POS_V1},
    {"わず", "う", "negative (-zu)", POS_ANY, POS_V5U},
    {"かず", "く", "negative (-zu)", POS_ANY, POS_V5K},
    {"がず", "ぐ", "negative (-zu)", POS_ANY, POS_V5G},
    {"さず", "す", "negative (-zu)", POS_ANY, POS_V5S},
    {"たず", "つ", "negative (-zu)", POS_ANY, POS_V5T},
    {"まず", "む", "negative (-zu)", POS_ANY, POS_V5M},
    {"らず", "る", "negative (-zu)", POS_ANY, POS_V5R},
    {"せず", "する", "negative (-zu)", POS_ANY, POS_VS_I},

    // Polite forms
    {"します", "す", "polite", POS_ANY, POS_V5S},
    {"しました", "す", "polite past", POS_ANY, POS_V5S},
    {"しません", "す", "polite negative", POS_ANY, POS_V5S},
    {"しませんでした", "す", "polite neg past", POS_ANY, POS_V5S},
    {"きます", "く", "polite", POS_ANY, POS_V5K},
    {"きました", "く", "polite past", POS_ANY, POS_V5K},
    {"きません", "く", "polite negative", POS_ANY, POS_V5K},
    {"ぎます", "ぐ", "polite", POS_ANY, POS_V5G},
    {"ぎました", "ぐ", "polite past", POS_ANY, POS_V5G},
    {"ぎません", "ぐ", "polite negative", POS_ANY, POS_V5G},
    {"ちます", "つ", "polite", POS_ANY, POS_V5T},
    {"ちました", "つ", "polite past", POS_ANY, POS_V5T},
    {"ちません", "つ", "polite negative", POS_ANY, POS_V5T},
    {"います", "う", "polite", POS_ANY, POS_V5U},
    {"いました", "う", "polite past", POS_ANY, POS_V5U},
    {"いません", "う", "polite negative", POS_ANY, POS_V5U},
    {"ります", "る", "polite", POS_ANY, POS_V5R},
    {"りました", "る", "polite past", POS_ANY, POS_V5R},
    {"りません", "る", "polite negative", POS_ANY, POS_V5R},
    {"みます", "む", "polite", POS_ANY, POS_V5M},
    {"みました", "む", "polite past", POS_ANY, POS_V5M},
    {"みません", "む", "polite negative", POS_ANY, POS_V5M},
    {"びます", "ぶ", "polite", POS_ANY, POS_V5B},
    {"びました", "ぶ", "polite past", POS_ANY, POS_V5B},
    {"びません", "ぶ", "polite negative", POS_ANY, POS_V5B},
    {"ます", "る", "polite", POS_ANY, POS_V1},
    {"ました", "る", "polite past", POS_ANY, POS_V1},
    {"ません", "る", "polite negative", POS_ANY, POS_V1},
    {"ませんでした", "る", "polite neg past", POS_ANY, POS_V1},
    {"ましょう", "る", "polite volitional", POS_ANY, POS_V1},
    {"ましょう", "する", "polite volitional", POS_ANY, POS_VS_I},

    // Volitional forms
    {"そう", "す", "volitional", POS_ANY, POS_V5S},
    {"こう", "く", "volitional", POS_ANY, POS_V5K},
    {"ごう", "ぐ", "volitional", POS_ANY, POS_V5G},
    {"とう", "つ", "volitional", POS_ANY, POS_V5T},
    {"おう", "う", "volitional", POS_ANY, POS_V5U},
    {"ろう", "る", "volitional", POS_ANY, POS_V5R},
    {"もう", "む", "volitional", POS_ANY, POS_V5M},
    {"ぼう", "ぶ", "volitional", POS_ANY, POS_V5B},
    {"よう", "る", "volitional", POS_ANY, POS_V1},

    // Causative / Passive / Potential
    {"させられる", "る", "causative, passive", POS_V1, POS_V1},
    {"させられた", "る", "causative, passive, past", POS_ANY, POS_V1},
    {"させる", "る", "causative", POS_V1, POS_V1},
    {"させた", "る", "causative, past", POS_ANY, POS_V1},
    {"られる", "る", "passive/potential", POS_V1, POS_V1},
    {"られた", "る", "passive/potential, past", POS_ANY, POS_V1},
    {"される", "す", "passive", POS_V1, POS_V5S},
    {"かれる", "く", "passive", POS_V1, POS_V5K},
    {"がれる", "ぐ", "passive", POS_V1, POS_V5G},
    {"たれる", "つ", "passive", POS_V1, POS_V5T},
    {"われる", "う", "passive", POS_V1, POS_V5U},
    {"られる", "る", "passive", POS_V1, POS_V5R},
    {"まれる", "む", "passive", POS_V1, POS_V5M},
    {"ばれる", "ぶ", "passive", POS_V1, POS_V5B},
    {"せる", "す", "potential", POS_V1, POS_V5S},
    {"ける", "く", "potential", POS_V1, POS_V5K},
    {"げる", "ぐ", "potential", POS_V1, POS_V5G},
    {"てる", "つ", "potential", POS_V1, POS_V5T},
    {"える", "う", "potential", POS_V1, POS_V5U},
    {"れる", "る", "potential", POS_V1, POS_V5R},
    {"める", "む", "potential", POS_V1, POS_V5M},
    {"べる", "ぶ", "potential", POS_V1, POS_V5B},

    // Godan causatives (-seru / -sasu)
    {"かせる", "く", "causative", POS_V1, POS_V5K},
    {"がせる", "ぐ", "causative", POS_V1, POS_V5G},
    {"たせる", "つ", "causative", POS_V1, POS_V5T},
    {"ばせる", "ぶ", "causative", POS_V1, POS_V5B},
    {"ませる", "む", "causative", POS_V1, POS_V5M},
    {"らせる", "る", "causative", POS_V1, POS_V5R},
    {"わせる", "う", "causative", POS_V1, POS_V5U},
    {"させる", "す", "causative", POS_V1, POS_V5S},
    {"かす", "く", "causative", POS_V5S, POS_V5K},
    {"たす", "つ", "causative", POS_V5S, POS_V5T},
    {"ばす", "ぶ", "causative", POS_V5S, POS_V5B},
    {"ます", "む", "causative", POS_V5S, POS_V5M},
    {"らす", "る", "causative", POS_V5S, POS_V5R},
    {"わす", "う", "causative", POS_V5S, POS_V5U},
    {"ません", "ない", "polite negative", POS_ANY, POS_ADJ_I | POS_EXP},

    // Desiderative (-tai)
    {"したい", "す", "desiderative (-tai)", POS_ADJ_I, POS_V5S},
    {"きたい", "く", "desiderative (-tai)", POS_ADJ_I, POS_V5K},
    {"ぎたい", "ぐ", "desiderative (-tai)", POS_ADJ_I, POS_V5G},
    {"ちたい", "つ", "desiderative (-tai)", POS_ADJ_I, POS_V5T},
    {"いたい", "う", "desiderative (-tai)", POS_ADJ_I, POS_V5U},
    {"りたい", "る", "desiderative (-tai)", POS_ADJ_I, POS_V5R},
    {"みたい", "む", "desiderative (-tai)", POS_ADJ_I, POS_V5M},
    {"びたい", "ぶ", "desiderative (-tai)", POS_ADJ_I, POS_V5B},
    {"たい", "る", "desiderative (-tai)", POS_ADJ_I, POS_V1},
    {"たくない", "る", "desiderative negative", POS_ANY, POS_V1},
    {"たかった", "る", "desiderative past", POS_ANY, POS_V1},

    // Conditionals
    {"せば", "す", "conditional (-eba)", POS_ANY, POS_V5S},
    {"けば", "く", "conditional (-eba)", POS_ANY, POS_V5K},
    {"げば", "ぐ", "conditional (-eba)", POS_ANY, POS_V5G},
    {"てば", "つ", "conditional (-eba)", POS_ANY, POS_V5T},
    {"えば", "う", "conditional (-eba)", POS_ANY, POS_V5U},
    {"れば", "る", "conditional (-eba)", POS_ANY, POS_V5R},
    {"れば", "る", "conditional (-eba)", POS_ANY, POS_V1},
    {"めば", "む", "conditional (-eba)", POS_ANY, POS_V5M},
    {"べば", "ぶ", "conditional (-eba)", POS_ANY, POS_V5B},
    {"ければ", "い", "conditional (-eba)", POS_ANY, POS_ADJ_I},
    {"たら", "た", "conditional (-tara)", POS_ANY, POS_ANY},
    {"だら", "だ", "conditional (-tara)", POS_ANY, POS_ANY},

    // Irregular Kuru (hiragana & kanji)
    {"こない", "くる", "negative", POS_ANY, POS_VK},
    {"こなかった", "くる", "negative past", POS_ANY, POS_VK},
    {"きます", "くる", "polite", POS_ANY, POS_VK},
    {"きました", "くる", "polite past", POS_ANY, POS_VK},
    {"きません", "くる", "polite negative", POS_ANY, POS_VK},
    {"きて", "くる", "te-form", POS_ANY, POS_VK},
    {"きた", "くる", "past", POS_ANY, POS_VK},
    {"こよう", "くる", "volitional", POS_ANY, POS_VK},
    {"くれば", "くる", "conditional (-eba)", POS_ANY, POS_VK},
    {"こられる", "くる", "potential/passive", POS_ANY, POS_VK},
    {"こさせる", "くる", "causative", POS_ANY, POS_VK},
    {"こい", "くる", "imperative", POS_ANY, POS_VK},
    {"来ない", "来る", "negative", POS_ANY, POS_VK},
    {"来なかった", "来る", "negative past", POS_ANY, POS_VK},
    {"来ます", "来る", "polite", POS_ANY, POS_VK},
    {"来ました", "来る", "polite past", POS_ANY, POS_VK},
    {"来ません", "来る", "polite negative", POS_ANY, POS_VK},
    {"来て", "来る", "te-form", POS_ANY, POS_VK},
    {"来た", "来る", "past", POS_ANY, POS_VK},
    {"来よう", "来る", "volitional", POS_ANY, POS_VK},
    {"来れば", "来る", "conditional (-eba)", POS_ANY, POS_VK},
    {"来られる", "来る", "potential/passive", POS_ANY, POS_VK},
    {"来させる", "来る", "causative", POS_ANY, POS_VK},
    {"来い", "来る", "imperative", POS_ANY, POS_VK},

    // Imperative & na-adj
    {"なさい", "る", "imperative", POS_ANY, POS_V1},
    {"いなさい", "う", "imperative", POS_ANY, POS_V5U},
    {"きなさい", "く", "imperative", POS_ANY, POS_V5K},
    {"ぎなさい", "ぐ", "imperative", POS_ANY, POS_V5G},
    {"しなさい", "す", "imperative", POS_ANY, POS_V5S},
    {"しなさい", "する", "imperative", POS_ANY, POS_VS_I},
    {"ちなさい", "つ", "imperative", POS_ANY, POS_V5T},
    {"みなさい", "む", "imperative", POS_ANY, POS_V5M},
    {"りなさい", "る", "imperative", POS_ANY, POS_V5R},
    {"ろ", "る", "imperative", POS_ANY, POS_V1},
    {"よ", "る", "imperative", POS_ANY, POS_V1},
    {"しろ", "する", "imperative", POS_ANY, POS_VS_I},
    {"こい", "くる", "imperative", POS_ANY, POS_VK},
    {"な", "", "na-adj", POS_ANY, POS_ADJ_NA},

    // Adjective ku-form + naru / suru & adverbial
    {"くなる", "い", "become (-ku naru)", POS_ANY, POS_ADJ_I},
    {"くなった", "い", "become (-ku naru), past", POS_ANY, POS_ADJ_I},
    {"くなって", "い", "become (-ku naru), te-form", POS_ANY, POS_ADJ_I},
    {"くならない", "い", "become (-ku naru), negative", POS_ANY, POS_ADJ_I},
    {"くならなかった", "い", "become (-ku naru), negative past", POS_ANY, POS_ADJ_I},
    {"くなります", "い", "become (-ku naru), polite", POS_ANY, POS_ADJ_I},
    {"くなりました", "い", "become (-ku naru), polite past", POS_ANY, POS_ADJ_I},
    {"くなりません", "い", "become (-ku naru), polite negative", POS_ANY, POS_ADJ_I},
    {"くなれば", "い", "become (-ku naru), conditional (-eba)", POS_ANY, POS_ADJ_I},
    {"くなったら", "い", "become (-ku naru), conditional (-tara)", POS_ANY, POS_ADJ_I},
    {"くなっている", "い", "become (-ku naru), continuous", POS_ANY, POS_ADJ_I},
    {"くなっていた", "い", "become (-ku naru), continuous, past", POS_ANY, POS_ADJ_I},
    {"くなってる", "い", "become (-ku naru), continuous", POS_ANY, POS_ADJ_I},
    {"くなってた", "い", "become (-ku naru), continuous, past", POS_ANY, POS_ADJ_I},
    {"くする", "い", "make (-ku suru)", POS_ANY, POS_ADJ_I},
    {"くした", "い", "make (-ku suru), past", POS_ANY, POS_ADJ_I},
    {"くして", "い", "make (-ku suru), te-form", POS_ANY, POS_ADJ_I},
    {"くしない", "い", "make (-ku suru), negative", POS_ANY, POS_ADJ_I},
    {"くしなかった", "い", "make (-ku suru), negative past", POS_ANY, POS_ADJ_I},
    {"くします", "い", "make (-ku suru), polite", POS_ANY, POS_ADJ_I},
    {"くしました", "い", "make (-ku suru), polite past", POS_ANY, POS_ADJ_I},
    {"くしません", "い", "make (-ku suru), polite negative", POS_ANY, POS_ADJ_I},
    {"くて", "い", "i-adj te", POS_ANY, POS_ADJ_I},
    {"く", "い", "i-adj adv", POS_ANY, POS_ADJ_I},
    {"そう", "い", "looks like", POS_ANY, POS_ADJ_I},
    {"すぎる", "い", "excessive (-sugiru)", POS_ANY, POS_ADJ_I},
};

struct CandidateTerm {
    std::string term;
    std::string reason;
    uint32_t reqPos;
    int stepCount;
};

static bool MatchesPosMask(const std::string &pos, uint32_t reqPos) {
    if (reqPos == POS_ANY || reqPos == (POS_V_TE | POS_V_DE)) return true;
    std::string p = pos;
    for (char &ch : p) {
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    }
    if ((reqPos & POS_V1) && (p.find("ichidan") != std::string::npos || p.find("v1") != std::string::npos)) return true;
    if ((reqPos & POS_V5U) && (p.find("with 'u' ending") != std::string::npos || p.find("v5u") != std::string::npos)) return true;
    if ((reqPos & POS_V5K) && (p.find("with 'ku' ending") != std::string::npos || p.find("v5k") != std::string::npos)) return true;
    if ((reqPos & POS_V5K_S) && (p.find("iku/yuku") != std::string::npos || p.find("v5k-s") != std::string::npos)) return true;
    if ((reqPos & POS_V5G) && (p.find("with 'gu' ending") != std::string::npos || p.find("v5g") != std::string::npos)) return true;
    if ((reqPos & POS_V5S) && (p.find("with 'su' ending") != std::string::npos || p.find("v5s") != std::string::npos)) return true;
    if ((reqPos & POS_V5T) && (p.find("with 'tsu' ending") != std::string::npos || p.find("v5t") != std::string::npos)) return true;
    if ((reqPos & POS_V5N) && (p.find("with 'nu' ending") != std::string::npos || p.find("v5n") != std::string::npos)) return true;
    if ((reqPos & POS_V5B) && (p.find("with 'bu' ending") != std::string::npos || p.find("v5b") != std::string::npos)) return true;
    if ((reqPos & POS_V5M) && (p.find("with 'mu' ending") != std::string::npos || p.find("v5m") != std::string::npos)) return true;
    if ((reqPos & POS_V5R) && (p.find("with 'ru' ending") != std::string::npos || p.find("-aru special class") != std::string::npos || p.find("v5r") != std::string::npos)) return true;
    if ((reqPos & POS_VK) && (p.find("kuru verb") != std::string::npos || p.find("vk") != std::string::npos)) return true;
    if ((reqPos & POS_VS) && (p.find("takes the aux. verb suru") != std::string::npos || p.find("vs") != std::string::npos)) return true;
    if ((reqPos & POS_VS_I) && (p.find("suru verb") != std::string::npos || p.find("vs-i") != std::string::npos || p.find("vs-s") != std::string::npos)) return true;
    if ((reqPos & POS_ADJ_I) && (p.find("keiyoushi") != std::string::npos || p.find("i-adj") != std::string::npos || p.find("adj-i") != std::string::npos)) return true;
    if ((reqPos & POS_ADJ_NA) && (p.find("adjectival") != std::string::npos || p.find("keiyodoshi") != std::string::npos || p.find("adj-na") != std::string::npos)) return true;
    if ((reqPos & POS_EXP) && (p.find("expressions") != std::string::npos || p.find("exp") != std::string::npos)) return true;
    return false;
}

static bool HasKatakana(const std::string &s) {
    for (uint32_t cp : Utf8ToCps(s)) {
        if (cp >= 0x30A1 && cp <= 0x30F6) return true;
    }
    return false;
}

static void GenerateDeinflections(const std::string &surface, std::vector<CandidateTerm> &out) {
    out.clear();
    out.push_back({surface, "", POS_ANY, 0});
    std::unordered_set<std::string> seenOut;
    seenOut.insert(surface + "|4294967295");

    auto cps = Utf8ToCps(surface);
    if (cps.empty()) return;
    uint32_t lastCp = cps.back();
    if (lastCp < 0x3041 || lastCp > 0x3096) return;

    struct QueueNode {
        std::string term;
        std::string reason;
        uint32_t curPos;
        int depth;
    };
    std::deque<QueueNode> q;
    q.push_back({surface, "", POS_ANY, 0});
    std::unordered_set<std::string> visited;
    visited.insert(surface + "|4294967295");

    struct MasuStemSuffix { const char *suf; const char *lbl; };
    static const MasuStemSuffix kMasuSufs[] = {
        {"にくい", "hard to (-nikui)"},
        {"やすい", "easy to (-yasui)"},
        {"づらい", "hard to (-zurai)"},
        {"すぎる", "excessive (-sugiru)"},
    };
    struct MasuStemMap { const char *stemChar; const char *repl; uint32_t outMask; const char *extraReason; };
    static const MasuStemMap kMasuMaps[] = {
        {"",   "る",   POS_V1,   nullptr},
        {"し", "す",   POS_V5S,  nullptr},
        {"き", "く",   POS_V5K,  nullptr},
        {"ぎ", "ぐ",   POS_V5G,  nullptr},
        {"ち", "つ",   POS_V5T,  nullptr},
        {"い", "う",   POS_V5U,  nullptr},
        {"り", "る",   POS_V5R,  nullptr},
        {"み", "む",   POS_V5M,  nullptr},
        {"び", "ぶ",   POS_V5B,  nullptr},
        {"に", "ぬ",   POS_V5N,  nullptr},
        {"し", "する", POS_VS_I, nullptr},
        {"し", "",     POS_VS,   "suru"},
        {"き", "くる", POS_VK,   nullptr},
        {"来", "来る", POS_VK,   nullptr},
    };

    auto tryEmit = [&](const std::string &cand, const std::string &rsn, uint32_t outMask, int nextDepth) {
        std::string key = cand + "|" + std::to_string(outMask);
        if (nextDepth < 4 && visited.insert(key).second) {
            q.push_back({cand, rsn, outMask, nextDepth});
        }
        if ((outMask & (POS_V_TE | POS_V_DE)) == 0 && seenOut.insert(key).second) {
            out.push_back({cand, rsn, outMask, nextDepth});
        }
    };

    size_t expansions = 0;
    while (!q.empty() && expansions < 256) {
        QueueNode cur = std::move(q.front());
        q.pop_front();
        if (cur.depth >= 4) continue;
        ++expansions;

        for (const auto &r : kRules) {
            if ((cur.curPos & r.reqMask) == 0) continue;
            if (!EndsWith(cur.term, r.kanaIn)) continue;
            size_t inLen = std::strlen(r.kanaIn);
            bool isFullOrChain = (r.outMask & (POS_VS_I | POS_VK | POS_V_TE | POS_V_DE)) != 0;
            if (isFullOrChain) {
                if (cur.term.size() < inLen) continue;
            } else {
                if (cur.term.size() <= inLen) continue;
            }
            std::string cand = ReplaceSuffix(cur.term, r.kanaIn, r.kanaOut);
            if (cand.empty()) continue;

            std::string rsn = cur.reason.empty() ? r.reason : (std::string(r.reason) + ", " + cur.reason);
            tryEmit(cand, rsn, r.outMask, cur.depth + 1);
        }

        // Verb masu-stem + -nikui / -yasui / -zurai / -sugiru
        if ((cur.curPos & POS_ADJ_I) != 0) {
            for (const auto &ms : kMasuSufs) {
                if (!EndsWith(cur.term, ms.suf)) continue;
                for (const auto &mm : kMasuMaps) {
                    std::string pat = std::string(mm.stemChar) + ms.suf;
                    if (!EndsWith(cur.term, pat.c_str())) continue;
                    bool isFull = (mm.outMask & (POS_VS_I | POS_VK)) != 0;
                    if (isFull ? (cur.term.size() < pat.size()) : (cur.term.size() <= pat.size())) continue;
                    std::string cand = ReplaceSuffix(cur.term, pat.c_str(), mm.repl);
                    if (cand.empty()) continue;
                    std::string stepLbl = mm.extraReason ? (std::string(mm.extraReason) + ", " + ms.lbl) : std::string(ms.lbl);
                    std::string rsn = cur.reason.empty() ? stepLbl : (stepLbl + ", " + cur.reason);
                    tryEmit(cand, rsn, mm.outMask, cur.depth + 1);
                }
            }
        }
    }
}

static uint32_t LargeToSmallKana(uint32_t cp) {
    switch (cp) {
        case 0x3042: return 0x3041; // あ -> ぁ
        case 0x3044: return 0x3043; // い -> ぃ
        case 0x3046: return 0x3045; // う -> ぅ
        case 0x3048: return 0x3047; // え -> ぇ
        case 0x304A: return 0x3049; // お -> ぉ
        case 0x3064: return 0x3063; // つ -> っ
        case 0x3084: return 0x3083; // や -> ゃ
        case 0x3086: return 0x3085; // ゆ -> ゅ
        case 0x3088: return 0x3087; // よ -> ょ
        case 0x30A2: return 0x30A1; // ア -> ァ
        case 0x30A4: return 0x30A3; // イ -> ィ
        case 0x30A6: return 0x30A5; // ウ -> ゥ
        case 0x30A8: return 0x30A7; // エ -> ェ
        case 0x30AA: return 0x30A9; // オ -> ォ
        case 0x30C4: return 0x30C3; // ツ -> ッ
        case 0x30E4: return 0x30E3; // や -> ャ
        case 0x30E6: return 0x30E5; // ユ -> ュ
        case 0x30E8: return 0x30E7; // ヨ -> ョ
        default: return 0;
    }
}

static uint32_t UnvoiceRendaku(uint32_t cp) {
    // Hiragana dakuten -> unvoiced: か行, さ行, た行, は行
    if (cp == 0x304C || cp == 0x304E || cp == 0x3050 || cp == 0x3052 || cp == 0x3054) return cp - 1;
    if (cp == 0x3056 || cp == 0x3058 || cp == 0x305A || cp == 0x305C || cp == 0x305E) return cp - 1;
    if (cp == 0x3060 || cp == 0x3062 || cp == 0x3065 || cp == 0x3067 || cp == 0x3069) return cp - 1;
    if (cp == 0x3070 || cp == 0x3073 || cp == 0x3076 || cp == 0x3079 || cp == 0x307C) return cp - 1;
    // Hiragana handakuten -> unvoiced: は行 (ぱ->は, etc.)
    if (cp == 0x3071 || cp == 0x3074 || cp == 0x3077 || cp == 0x307A || cp == 0x307D) return cp - 2;
    // Katakana dakuten & handakuten (+0x60)
    if (cp == 0x30AC || cp == 0x30AE || cp == 0x30B0 || cp == 0x30B2 || cp == 0x30B4) return cp - 1;
    if (cp == 0x30B6 || cp == 0x30B8 || cp == 0x30BA || cp == 0x30BC || cp == 0x30BE) return cp - 1;
    if (cp == 0x30C0 || cp == 0x30C2 || cp == 0x30C5 || cp == 0x30C7 || cp == 0x30C9) return cp - 1;
    if (cp == 0x30D0 || cp == 0x30D3 || cp == 0x30D6 || cp == 0x30D9 || cp == 0x30DC) return cp - 1;
    if (cp == 0x30D1 || cp == 0x30D4 || cp == 0x30D7 || cp == 0x30DA || cp == 0x30DD) return cp - 2;
    return 0;
}

enum CoarsePos : uint8_t {
    CPOS_BOS = 0,
    CPOS_NOUN,
    CPOS_PROPER,
    CPOS_PREFIX,
    CPOS_SUFFIX,
    CPOS_VERB,
    CPOS_ADJ_I,
    CPOS_ADJ_NA,
    CPOS_ADV,
    CPOS_PARTICLE,
    CPOS_COPULA,
    CPOS_RENDAKU_NOUN,
    CPOS_UNK,
    CPOS_COUNT
};

static CoarsePos ClassifyPos(const DictEntry &e, bool isRendaku, bool isParticle, bool isDeinflected, const std::string &surf) {
    if (isParticle) {
        if (surf == "です" || surf == "ます" || surf == "だ") return CPOS_COPULA;
        return CPOS_PARTICLE;
    }
    if (isRendaku) return CPOS_RENDAKU_NOUN;
    std::string p = e.pos;
    for (char &ch : p) {
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    }
    if (p.find("pokémon") != std::string::npos || p.find("pokemon") != std::string::npos ||
        p.find("custom") != std::string::npos || p.find("name (") != std::string::npos ||
        p.find("proper name") != std::string::npos) {
        return CPOS_PROPER;
    }
    if (p.find("prefix") != std::string::npos) return CPOS_PREFIX;
    if ((p.find("suffix") != std::string::npos || p.find("counter") != std::string::npos) &&
        p.find("noun") == std::string::npos) {
        return CPOS_SUFFIX;
    }
    if (p.find("particle") != std::string::npos) return CPOS_PARTICLE;
    if ((p.find("ichidan") != std::string::npos || p.find("godan") != std::string::npos ||
         p.find("kuru") != std::string::npos || p.find("verb") != std::string::npos) &&
        (p.find("noun") == std::string::npos || isDeinflected)) {
        return CPOS_VERB;
    }
    if (p.find("keiyoushi") != std::string::npos || p.find("i-adj") != std::string::npos ||
        p.find("adj-i") != std::string::npos) {
        return CPOS_ADJ_I;
    }
    if (p.find("keiyodoshi") != std::string::npos || p.find("adjectival") != std::string::npos ||
        p.find("adj-na") != std::string::npos) {
        return CPOS_ADJ_NA;
    }
    if (p.find("adverb") != std::string::npos || p.find("conjunction") != std::string::npos ||
        p.find("interjection") != std::string::npos || p.find("expression") != std::string::npos) {
        return CPOS_ADV;
    }
    return CPOS_NOUN;
}

static int TransCost(CoarsePos prev, CoarsePos cur) {
    if (prev == CPOS_BOS) {
        if (cur == CPOS_SUFFIX) return 40;
        if (cur == CPOS_PARTICLE) return 30;
        if (cur == CPOS_RENDAKU_NOUN) return 120;
        return 0;
    }
    if (cur == CPOS_RENDAKU_NOUN) {
        if (prev == CPOS_NOUN || prev == CPOS_PREFIX || prev == CPOS_ADJ_I ||
            prev == CPOS_ADJ_NA) {
            return -20;
        }
        if (prev == CPOS_PARTICLE || prev == CPOS_COPULA || prev == CPOS_UNK) {
            return 80;
        }
        return 0;
    }
    if (prev == CPOS_NOUN || prev == CPOS_PROPER || prev == CPOS_RENDAKU_NOUN) {
        if (cur == CPOS_PARTICLE) return -30;
        if (cur == CPOS_COPULA) return -25;
        if (prev != CPOS_RENDAKU_NOUN && cur == CPOS_SUFFIX) return -25;
        return 0;
    }
    if (prev == CPOS_PREFIX && cur == CPOS_NOUN) return -25;
    if ((prev == CPOS_ADJ_I || prev == CPOS_ADJ_NA) && cur == CPOS_NOUN) return -15;
    if (prev == CPOS_PARTICLE) {
        if (cur == CPOS_PARTICLE) return 15;
        if (cur == CPOS_NOUN || cur == CPOS_VERB || cur == CPOS_ADJ_I ||
            cur == CPOS_ADJ_NA || cur == CPOS_ADV || cur == CPOS_PROPER) {
            return -15;
        }
        return 0;
    }
    if (prev == CPOS_VERB && (cur == CPOS_PARTICLE || cur == CPOS_COPULA || cur == CPOS_NOUN)) return -10;
    return 0;
}

static bool IsArchaicPos(const std::string &pos) {
    std::string p = pos;
    for (char &ch : p) {
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    }
    return p.find("(archaic)") != std::string::npos ||
           p.find("archaic/") != std::string::npos ||
           p.find("precursor to the modern suru") != std::string::npos ||
           p.find("[arch]") != std::string::npos ||
           p.find("[obs]") != std::string::npos ||
           p.find("[obsc]") != std::string::npos;
}

static int NodeCost(const DictEntry &e, int len, uint32_t firstCp,
                    bool isParticle, bool isDeinflected, bool isRendaku)
{
    if (isParticle) {
        return (len == 1) ? 45 : (100 - 38 * len);
    }
    int cost = 100;
    if (len == 1) {
        cost += IsKanji(firstCp) ? 30 : 160;
    } else {
        cost -= 38 * len;
    }
    bool isCustomOrPoke = (e.pos.find("Pokémon") != std::string::npos ||
                           e.pos.find("Pokemon") != std::string::npos ||
                           e.pos.find("Custom") != std::string::npos);
    bool isProper = (!isCustomOrPoke &&
                     (e.pos.compare(0, 6, "Name (") == 0 ||
                      e.pos.compare(0, 11, "Proper Name") == 0));
    if (isCustomOrPoke) {
        cost -= 90;
    } else if (isProper) {
        cost += 65;
    } else if (e.freq > 0) {
        if (e.freq <= 500) cost -= 45;
        else if (e.freq <= 2000) cost -= 35;
        else if (e.freq <= 6000) cost -= 25;
        else if (e.freq <= 15000) cost -= 15;
        else if (e.freq <= 40000) cost -= 5;
        else cost += 5;
    } else {
        cost += 25;
    }
    if (IsArchaicPos(e.pos)) cost += 85;
    if (isDeinflected) cost -= 10;
    if (isRendaku) cost += (len >= 3) ? 45 : 90;
    return cost;
}

} // namespace

std::string KatakanaToHiragana(const std::string &utf8) {
    std::vector<uint32_t> cps = Utf8ToCps(utf8);
    for (uint32_t &cp : cps) {
        if (cp >= 0x30A1 && cp <= 0x30F6) cp -= 0x60;
    }
    return CpsToUtf8(cps, 0, cps.size());
}

std::vector<std::string> WrapPopupLines(const std::string &text, int maxCols) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size()) {
        size_t nl = text.find('\n', start);
        std::string para = (nl == std::string::npos) ? text.substr(start) : text.substr(start, nl - start);
        if (para.empty()) {
            lines.push_back("");
        } else {
            std::vector<uint32_t> cps = Utf8ToCps(para);
            size_t pos = 0;
            while (pos < cps.size()) {
                int cols = 0;
                size_t end = pos;
                size_t lastSpace = std::string::npos;
                while (end < cps.size()) {
                    int w = (cps[end] > 0x7E) ? 2 : 1;
                    if (cols + w > maxCols && end > pos) break;
                    if (cps[end] == ' ') lastSpace = end;
                    cols += w;
                    ++end;
                }
                if (end < cps.size() && lastSpace != std::string::npos && lastSpace > pos) {
                    lines.push_back(CpsToUtf8(cps, pos, lastSpace - pos));
                    pos = lastSpace + 1;
                } else {
                    if (end == pos) end = pos + 1;
                    lines.push_back(CpsToUtf8(cps, pos, end - pos));
                    pos = end;
                }
            }
        }
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return lines;
}

bool DictionaryEngine::Open(const char *jmdictPath, const char *kanjidicPath, std::string &err) {
    Close();
    if (!jmdictFile_.OpenRead(jmdictPath)) {
        err = "Missing " + std::string(jmdictPath);
        return false;
    }
    uint8_t hdr[28];
    if (!jmdictFile_.ReadExact(hdr, 28) || std::memcmp(hdr, "JMDICTOF", 8) != 0) {
        jmdictFile_.Close();
        err = "Invalid JMdict header";
        return false;
    }
    uint32_t ver = RdU32(hdr + 8);
    numBlocks_ = RdU32(hdr + 12);
    uint32_t numSparse = RdU32(hdr + 16);
    uint32_t sparseBytes = RdU32(hdr + 20);
    keyBlobBytes_ = RdU32(hdr + 24);
    if (ver != 1 || numSparse == 0 || numSparse > 200000 ||
        sparseBytes > 4U * 1024U * 1024U ||
        28ULL + (uint64_t)sparseBytes + (uint64_t)keyBlobBytes_ > jmdictFile_.GetSize()) {
        jmdictFile_.Close();
        err = "Unsupported JMdict version";
        return false;
    }

    sparseFileOff_ = 28;
    keyBlobFileOff_ = sparseFileOff_ + sparseBytes;
    blockOffTableFileOff_ = keyBlobFileOff_ + keyBlobBytes_;

    uint32_t offsBytePos = (sparseBytes + 3u) & ~3u;
    uint32_t totalBytes = offsBytePos + numSparse * 4u;
    uint8_t *base = nullptr;

#ifdef __3DS__
    uint32_t allocSz = (totalBytes + 0xFFFu) & ~0xFFFu;
    auto tryAllocAt = [&](u32 va) -> bool {
        u32 outAddr = 0;
        if (R_SUCCEEDED(svcControlMemoryUnsafe(&outAddr, va, allocSz,
                (MemOp)(MEMOP_REGION_SYSTEM | MEMOP_ALLOC),
                (MemPerm)(MEMPERM_READ | MEMPERM_WRITE))) && outAddr != 0) {
            sparseMem_ = (uint8_t *)(uintptr_t)outAddr;
            sparseMemAllocSz_ = allocSz;
            base = sparseMem_;
            return true;
        }
        outAddr = 0;
        if (R_SUCCEEDED(svcControlMemoryUnsafe(&outAddr, va, allocSz,
                (MemOp)(MEMOP_REGION_APP | MEMOP_ALLOC),
                (MemPerm)(MEMPERM_READ | MEMPERM_WRITE))) && outAddr != 0) {
            sparseMem_ = (uint8_t *)(uintptr_t)outAddr;
            sparseMemAllocSz_ = allocSz;
            base = sparseMem_;
            return true;
        }
        return false;
    };
    u32 scanAddr = 0x07430000u;
    while (scanAddr < 0x07F00000u) {
        MemInfo mi;
        PageInfo pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, scanAddr))) break;
        if (mi.state == MEMSTATE_FREE && mi.size >= allocSz) {
            u32 cand = (mi.base_addr < scanAddr) ? scanAddr : mi.base_addr;
            if (cand + allocSz <= mi.base_addr + mi.size && tryAllocAt(cand)) {
                break;
            }
        }
        u32 next = mi.base_addr + mi.size;
        if (next <= scanAddr) break;
        scanAddr = next;
    }
#endif

    if (!base) {
        sparseFallback_.resize(totalBytes);
        base = sparseFallback_.data();
    }

    if (!jmdictFile_.ReadExact(base, sparseBytes)) {
        Close();
        err = "Failed to read JMdict sparse index";
        return false;
    }

    uint32_t *offs = (uint32_t *)(base + offsBytePos);
    uint32_t count = 0;
    size_t sp = 0;
    for (uint32_t i = 0; i < numSparse && sp + 5 <= sparseBytes; ++i) {
        uint8_t kl = base[sp + 4];
        if (sp + 5 + kl > sparseBytes) break;
        offs[count++] = (uint32_t)sp;
        sp += 5 + kl;
    }
    sparseBlob_ = base;
    sparseOffs_ = offs;
    sparseCount_ = count;

    size_t nCacheSlots = 4;
#ifdef __3DS__
    if (*(const volatile uint8_t *)0x1FF80030 < 6) nCacheSlots = 2;
#endif
    cache_.resize(nCacheSlots);
    keyCache_.resize(nCacheSlots);

    if (kanjiFile_.OpenRead(kanjidicPath)) {
        uint8_t khdr[16];
        if (kanjiFile_.ReadExact(khdr, 16) &&
            (std::memcmp(khdr, "KANJIOF2", 8) == 0 || std::memcmp(khdr, "KANJIOFF", 8) == 0)) {
            kanjiCount_ = RdU32(khdr + 12);
        } else {
            kanjiFile_.Close();
        }
    }
    return true;
}

bool DictionaryEngine::OpenKanjiOnly(const char *kanjidicPath, std::string &err) {
    Close();
    if (!kanjidicPath || !kanjiFile_.OpenRead(kanjidicPath)) {
        err = "Missing " + std::string(kanjidicPath ? kanjidicPath : "");
        return false;
    }
    uint8_t khdr[16];
    if (!kanjiFile_.ReadExact(khdr, 16) ||
        (std::memcmp(khdr, "KANJIOF2", 8) != 0 && std::memcmp(khdr, "KANJIOFF", 8) != 0)) {
        kanjiFile_.Close();
        err = "Invalid kanjidic header";
        return false;
    }
    kanjiCount_ = RdU32(khdr + 12);
    if (kanjiCount_ == 0) {
        kanjiFile_.Close();
        err = "Empty kanjidic";
        return false;
    }
    return true;
}

void DictionaryEngine::Close() {
    jmdictFile_.Close();
    kanjiFile_.Close();
#ifdef __3DS__
    if (sparseMem_ && sparseMemAllocSz_) {
        svcControlMemoryUnsafe(nullptr, (u32)(uintptr_t)sparseMem_, sparseMemAllocSz_, MEMOP_FREE, (MemPerm)0);
    }
#endif
    sparseMem_ = nullptr;
    sparseMemAllocSz_ = 0;
    sparseFallback_.clear();
    sparseFallback_.shrink_to_fit();
    sparseBlob_ = nullptr;
    sparseOffs_ = nullptr;
    sparseCount_ = 0;
    cache_.clear();
    keyCache_.clear();
    userEntries_.clear();
    numBlocks_ = 0;
    kanjiCount_ = 0;
}

static std::string TrimAsciiSpaces(const std::string &s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
    return s.substr(b, e - b);
}

static std::string UnescapeNewlines(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == 'n') {
            out.push_back('\n');
            ++i;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

size_t DictionaryEngine::LoadUserTsv(const char *tsvPath, uint8_t priority) {
    if (!tsvPath || !*tsvPath) return 0;
    OfflineFile f;
    if (!f.OpenRead(tsvPath)) return 0;
    uint64_t sz = f.GetSize();
    if (sz == 0 || sz > 2 * 1024 * 1024) return 0;

    std::string buf((size_t)sz, '\0');
    if (!f.ReadExact(&buf[0], (size_t)sz)) return 0;

    size_t pos = 0;
    if (buf.size() >= 3 && (uint8_t)buf[0] == 0xEF && (uint8_t)buf[1] == 0xBB && (uint8_t)buf[2] == 0xBF) {
        pos = 3;
    }

    size_t addedRows = 0;
    const size_t kMaxUserEntries = 8000;
    while (pos < buf.size() && userEntries_.size() < kMaxUserEntries) {
        size_t nl = buf.find('\n', pos);
        std::string line = (nl == std::string::npos) ? buf.substr(pos) : buf.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? buf.size() : nl + 1;

        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string trimmed = TrimAsciiSpaces(line);
        if (trimmed.empty() || trimmed[0] == '#') continue;

        std::vector<std::string> cols;
        size_t cpos = 0;
        for (;;) {
            size_t tab = line.find('\t', cpos);
            if (tab == std::string::npos) {
                cols.push_back(line.substr(cpos));
                break;
            }
            cols.push_back(line.substr(cpos, tab - cpos));
            cpos = tab + 1;
        }
        if (cols.size() < 2) continue;

        std::string surface = TrimAsciiSpaces(cols[0]);
        std::string reading, posTag = "Custom", gloss;
        if (cols.size() == 2) {
            gloss = TrimAsciiSpaces(cols[1]);
        } else if (cols.size() == 3) {
            reading = TrimAsciiSpaces(cols[1]);
            gloss = TrimAsciiSpaces(cols[2]);
        } else {
            reading = TrimAsciiSpaces(cols[1]);
            posTag = TrimAsciiSpaces(cols[2]);
            if (posTag.empty()) posTag = "Custom";
            gloss = TrimAsciiSpaces(cols[3]);
            for (size_t ci = 4; ci < cols.size(); ++ci) {
                std::string extra = TrimAsciiSpaces(cols[ci]);
                if (!extra.empty()) {
                    if (!gloss.empty()) gloss.push_back(' ');
                    gloss += extra;
                }
            }
        }
        if (surface.empty() || gloss.empty()) continue;
        gloss = UnescapeNewlines(gloss);

        UserEntry ue;
        ue.key = surface;
        ue.headword = surface;
        ue.reading = reading;
        ue.pos = posTag;
        ue.gloss = gloss;
        ue.priority = priority;
        userEntries_.push_back(ue);

        if (!reading.empty() && reading != surface && userEntries_.size() < kMaxUserEntries) {
            ue.key = reading;
            userEntries_.push_back(std::move(ue));
        }
        ++addedRows;
    }
    return addedRows;
}

size_t DictionaryEngine::LoadUserDictsForTitle(const char *userDictDir, uint64_t titleId) {
    userEntries_.clear();
    if (!userDictDir || !*userDictDir) return 0;

    std::string dir(userDictDir);
    if (!dir.empty() && dir.back() == '/') dir.pop_back();

    if (titleId != 0) {
        char tidUpper[32], tidLower[32];
        std::snprintf(tidUpper, sizeof(tidUpper), "%016llX.tsv", (unsigned long long)titleId);
        std::snprintf(tidLower, sizeof(tidLower), "%016llx.tsv", (unsigned long long)titleId);
        std::string upPath = dir + "/" + tidUpper;
        if (LoadUserTsv(upPath.c_str(), 0) == 0) {
            std::string lowPath = dir + "/" + tidLower;
            LoadUserTsv(lowPath.c_str(), 0);
        }
    }

    std::string globalPath = dir + "/global.tsv";
    LoadUserTsv(globalPath.c_str(), 1);

    std::stable_sort(userEntries_.begin(), userEntries_.end(),
        [](const UserEntry &a, const UserEntry &b) {
            if (a.key != b.key) return a.key < b.key;
            return a.priority < b.priority;
        });
    return userEntries_.size();
}

bool DictionaryEngine::ReadBlock(uint32_t blockId, const std::vector<uint8_t> *&outData) {
    if (!jmdictFile_.IsOpen() || blockId >= numBlocks_) return false;
    ++cacheStamp_;
    int lruIdx = 0;
    uint32_t minStamp = 0xFFFFFFFFu;
    for (size_t i = 0; i < cache_.size(); ++i) {
        if (cache_[i].blockId == blockId) {
            cache_[i].stamp = cacheStamp_;
            outData = &cache_[i].data;
            return true;
        }
        if (cache_[i].stamp < minStamp) {
            minStamp = cache_[i].stamp;
            lruIdx = (int)i;
        }
    }

    cache_[lruIdx].blockId = 0xFFFFFFFFu;
    std::vector<uint8_t>().swap(cache_[lruIdx].data);

    uint8_t offBuf[8];
    if (!jmdictFile_.SeekSet(blockOffTableFileOff_ + (uint64_t)blockId * 4) ||
        !jmdictFile_.ReadExact(offBuf, 8)) return false;
    uint32_t bStart = RdU32(offBuf);
    uint32_t bEnd = RdU32(offBuf + 4);
    if (bEnd <= bStart || bEnd - bStart > 32768) return false;

    std::vector<uint8_t> comp(bEnd - bStart);
    if (!jmdictFile_.SeekSet(bStart) || !jmdictFile_.ReadExact(comp.data(), comp.size())) return false;

    std::vector<uint8_t> raw(16384);
    uLongf destLen = (uLongf)raw.size();
    if (uncompress(raw.data(), &destLen, comp.data(), (uLong)comp.size()) != Z_OK) {
        return false;
    }
    raw.resize((size_t)destLen);

    cache_[lruIdx].blockId = blockId;
    cache_[lruIdx].stamp = cacheStamp_;
    cache_[lruIdx].data = std::move(raw);
    outData = &cache_[lruIdx].data;
    return true;
}

bool DictionaryEngine::DecodeEntryAt(uint32_t blockId, uint16_t offInBlock, DictEntry &out) {
    const std::vector<uint8_t> *blk = nullptr;
    if (!ReadBlock(blockId, blk) || !blk) return false;
    if ((size_t)offInBlock + 10 > blk->size()) return false;
    const uint8_t *p = blk->data() + offInBlock;
    uint32_t freq = RdU32(p);
    uint8_t hwLen = p[4], rdLen = p[5], posLen = p[6], jlptLen = p[7];
    uint16_t glLen = RdU16(p + 8);
    size_t pos = offInBlock + 10;
    if (pos + hwLen + rdLen + posLen + jlptLen + glLen > blk->size()) return false;

    out.headword.assign((const char *)(blk->data() + pos), hwLen); pos += hwLen;
    out.reading.assign((const char *)(blk->data() + pos), rdLen);  pos += rdLen;
    out.pos.assign((const char *)(blk->data() + pos), posLen);      pos += posLen;
    std::string jlpt((const char *)(blk->data() + pos), jlptLen);   pos += jlptLen;
    std::string gloss((const char *)(blk->data() + pos), glLen);

    out.freq = freq;
    if (!jlpt.empty() && freq > 0) out.rankJlpt = jlpt + " #" + std::to_string(freq);
    else if (!jlpt.empty()) out.rankJlpt = jlpt;
    else if (freq > 0) out.rankJlpt = "#" + std::to_string(freq);
    else out.rankJlpt.clear();

    out.wrappedLines = WrapPopupLines(gloss, 38);
    out.found = true;
    return true;
}

bool DictionaryEngine::LookupSurface(const std::string &surface, std::vector<DictEntry> &out, int maxResults) {
    if (surface.empty() || maxResults <= 0) return false;

    int added = 0;
    std::vector<std::pair<std::string, std::string>> seenUser;
    if (!userEntries_.empty()) {
        auto it = std::lower_bound(userEntries_.begin(), userEntries_.end(), surface,
            [](const UserEntry &e, const std::string &k) { return e.key < k; });
        while (it != userEntries_.end() && it->key == surface && added < maxResults) {
            DictEntry e;
            e.matchedSurface = surface;
            e.headword = it->headword;
            e.reading = it->reading;
            e.pos = it->pos;
            e.rankJlpt = "Custom";
            e.freq = 1;
            e.wrappedLines = WrapPopupLines(it->gloss, 38);
            e.found = true;
            seenUser.push_back(std::make_pair(e.headword, e.reading));
            out.push_back(std::move(e));
            ++added;
            ++it;
        }
    }

    if (added >= maxResults || !jmdictFile_.IsOpen() || sparseCount_ == 0 || !sparseBlob_ || !sparseOffs_) {
        return added > 0;
    }

    // Binary search sparse index for largest index i where key <= surface
    size_t lo = 0, hi = sparseCount_;
    while (lo + 1 < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint32_t off = sparseOffs_[mid];
        uint8_t kl = sparseBlob_[off + 4];
        const char *kp = (const char *)(sparseBlob_ + off + 5);
        size_t cmpLen = (kl < surface.size()) ? (size_t)kl : surface.size();
        int cmp = std::memcmp(kp, surface.data(), cmpLen);
        if (cmp < 0 || (cmp == 0 && kl <= surface.size())) lo = mid;
        else hi = mid;
    }

    uint32_t startOff = RdU32(sparseBlob_ + sparseOffs_[lo]);
    uint32_t endOff = (lo + 1 < sparseCount_) ? RdU32(sparseBlob_ + sparseOffs_[lo + 1]) : keyBlobBytes_;
    if (endOff <= startOff || endOff - startOff > 65536) return false;

    const std::vector<uint8_t> *chunkPtr = nullptr;
    ++cacheStamp_;
    int lruIdx = 0;
    uint32_t minStamp = 0xFFFFFFFFu;
    for (size_t i = 0; i < keyCache_.size(); ++i) {
        if (keyCache_[i].blockId == (uint32_t)lo) {
            keyCache_[i].stamp = cacheStamp_;
            chunkPtr = &keyCache_[i].data;
            break;
        }
        if (keyCache_[i].stamp < minStamp) {
            minStamp = keyCache_[i].stamp;
            lruIdx = (int)i;
        }
    }
    if (!chunkPtr) {
        std::vector<uint8_t> tmp(endOff - startOff);
        if (!jmdictFile_.SeekSet(keyBlobFileOff_ + startOff) ||
            !jmdictFile_.ReadExact(tmp.data(), tmp.size())) return false;
        keyCache_[lruIdx].blockId = (uint32_t)lo;
        keyCache_[lruIdx].stamp = cacheStamp_;
        keyCache_[lruIdx].data = std::move(tmp);
        chunkPtr = &keyCache_[lruIdx].data;
    }
    const std::vector<uint8_t> &chunk = *chunkPtr;

    size_t p = 0;
    while (p + 2 <= chunk.size()) {
        uint8_t kl = chunk[p++];
        if (p + kl + 1 > chunk.size()) break;
        std::string key((const char *)(chunk.data() + p), kl);
        p += kl;
        uint8_t cnt = chunk[p++];
        if (p + (size_t)cnt * 6 > chunk.size()) break;

        if (key == surface) {
            for (uint8_t i = 0; i < cnt && added < maxResults; ++i) {
                uint32_t bid = RdU32(chunk.data() + p + i * 6);
                uint16_t off = RdU16(chunk.data() + p + i * 6 + 4);
                DictEntry e;
                if (DecodeEntryAt(bid, off, e)) {
                    bool dup = false;
                    for (const auto &su : seenUser) {
                        if (su.first == e.headword && su.second == e.reading) {
                            dup = true;
                            break;
                        }
                    }
                    if (dup) continue;
                    e.matchedSurface = surface;
                    out.push_back(std::move(e));
                    ++added;
                }
            }
            return added > 0;
        }
        if (key > surface) break;
        p += (size_t)cnt * 6;
    }
    return added > 0;
}

bool DictionaryEngine::LookupKanjiDetails(uint32_t cp, KanjiDetails &out) {
    out = KanjiDetails();
    if (!kanjiFile_.IsOpen() || kanjiCount_ == 0) return false;
    uint32_t lo = 0, hi = kanjiCount_;
    uint8_t idxBuf[10];
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (!kanjiFile_.SeekSet(16 + (uint64_t)mid * 10) || !kanjiFile_.ReadExact(idxBuf, 10)) return false;
        uint32_t mcp = RdU32(idxBuf);
        if (mcp == cp) {
            uint32_t dataOff = RdU32(idxBuf + 4);
            uint16_t recLen = RdU16(idxBuf + 8);
            if (recLen < 21 || recLen > 20480) return false;
            std::vector<uint8_t> rec(recLen);
            if (!kanjiFile_.SeekSet(dataOff) || !kanjiFile_.ReadExact(rec.data(), recLen)) return false;

            const uint8_t *r = rec.data();
            out.cp = cp;
            out.literal = CpsToUtf8({cp}, 0, 1);
            out.freq = RdU16(r + 0);
            out.radNum = RdU16(r + 2);
            out.strokes = r[4];
            out.grade = r[5];
            out.jlpt = r[6];
            uint8_t rcL = r[7], rbL = r[8], rrL = r[9], rmL = r[10];
            uint8_t onL = r[11], kunL = r[12], nanL = r[13], phL = r[14];
            uint16_t mnL = RdU16(r + 15), cpL = RdU16(r + 17), stZ = RdU16(r + 19);
            size_t p = 21;
            if (p + rcL + rbL + rrL + rmL + onL + kunL + nanL + phL + mnL + cpL + stZ > recLen) return false;

            out.radChar.assign((const char *)(r + p), rcL); p += rcL;
            out.radBase.assign((const char *)(r + p), rbL); p += rbL;
            out.radReading.assign((const char *)(r + p), rrL); p += rrL;
            out.radMeaning.assign((const char *)(r + p), rmL); p += rmL;
            out.onReadings.assign((const char *)(r + p), onL); p += onL;
            out.kunReadings.assign((const char *)(r + p), kunL); p += kunL;
            out.nanori.assign((const char *)(r + p), nanL); p += nanL;
            out.phonetic.assign((const char *)(r + p), phL); p += phL;
            out.meanings.assign((const char *)(r + p), mnL); p += mnL;
            std::string compJoined((const char *)(r + p), cpL); p += cpL;

            size_t cs = 0;
            while (cs < compJoined.size()) {
                size_t sep = compJoined.find('\x1f', cs);
                if (sep == std::string::npos) {
                    out.components.push_back(compJoined.substr(cs));
                    break;
                }
                if (sep > cs) out.components.push_back(compJoined.substr(cs, sep - cs));
                cs = sep + 1;
            }

            if (stZ > 0) {
                std::vector<uint8_t> rawBits(14400);
                uLongf dlen = 14400;
                if (uncompress(rawBits.data(), &dlen, r + p, stZ) == Z_OK && (dlen == 14400 || dlen == 1800)) {
                    rawBits.resize((size_t)dlen);
                    out.strokeBits120 = std::move(rawBits);
                }
            }
            out.found = true;
            return true;
        }
        if (mcp < cp) lo = mid + 1;
        else hi = mid;
    }
    return false;
}

bool DictionaryEngine::LookupKanji(uint32_t cp, DictEntry &outEntry) {
    KanjiDetails kd;
    if (!LookupKanjiDetails(cp, kd)) return false;
    outEntry.headword = kd.literal;
    outEntry.matchedSurface = kd.literal;
    outEntry.contextText = kd.literal;
    outEntry.reading = kd.onReadings.empty() ? kd.kunReadings : kd.onReadings;
    outEntry.pos = "Kanji (" + std::to_string(kd.strokes) + " strokes"
                 + (kd.grade > 0 ? (", Grade " + std::to_string(kd.grade)) : "") + ")";
    if (kd.jlpt > 0) outEntry.rankJlpt = "N" + std::to_string(kd.jlpt);
    else if (kd.freq > 0) outEntry.rankJlpt = "#" + std::to_string(kd.freq);
    else outEntry.rankJlpt.clear();

    std::string body;
    if (!kd.meanings.empty()) body += "• Meanings: " + kd.meanings + "\n";
    if (!kd.onReadings.empty()) body += "音: " + kd.onReadings + "\n";
    if (!kd.kunReadings.empty()) body += "訓: " + kd.kunReadings + "\n";
    if (!kd.components.empty()) {
        body += "Components: ";
        for (size_t i = 0; i < kd.components.size(); ++i) {
            if (i > 0) body += "  ";
            body += kd.components[i];
        }
    }
    outEntry.wrappedLines = WrapPopupLines(body, 38);
    outEntry.found = true;
    return true;
}

static int ScoreLookupEntry(const DictEntry &e, const std::string &rawSub,
                            const std::string &qSurf, const CandidateTerm &cand,
                            bool isRendaku, int pos, int len, int charIdx,
                            int tokStart, int tokEnd, uint8_t tokCpos,
                            bool snapToWordStart)
{
    int score = 0;

    // 1. Viterbi segmentation alignment & cursor coverage
    if (snapToWordStart) {
        if (tokStart >= 0 && pos == tokStart && pos + len == tokEnd) {
            score += 400;
        } else if (tokStart >= 0 && pos == tokStart && pos <= charIdx && charIdx < pos + len) {
            score += 180;
        } else if (pos == charIdx) {
            score += 80;
        }
    } else {
        if (pos == charIdx && tokStart == charIdx && pos + len == tokEnd) {
            score += 400;
        } else if (pos == charIdx && tokEnd > charIdx && pos + len == tokEnd) {
            score += 160;
        } else if (pos == charIdx) {
            score += 80;
        }
    }
    if (pos <= charIdx && charIdx < pos + len) {
        score += 60;
    }
    score += len * 55;

    // 2. Surface match (kanji vs kana)
    bool hasKanjiSub = false;
    for (uint32_t cp : Utf8ToCps(rawSub)) {
        if (IsKanji(cp)) { hasKanjiSub = true; break; }
    }
    if (hasKanjiSub) {
        if (e.headword == qSurf || e.headword == rawSub) {
            score += 500;
        }
    } else {
        std::string qHira = HasKatakana(qSurf) ? KatakanaToHiragana(qSurf) : qSurf;
        std::string rHira = HasKatakana(e.reading) ? KatakanaToHiragana(e.reading) : e.reading;
        if (e.reading == qSurf || rHira == qHira) {
            bool hwHasKanji = false;
            for (uint32_t cp : Utf8ToCps(e.headword)) {
                if (IsKanji(cp)) { hwHasKanji = true; break; }
            }
            if (!hwHasKanji) {
                score += 300;
            } else if (e.pos.find("[uk]") != std::string::npos ||
                       e.pos.find("usually written using kana") != std::string::npos) {
                score += 240;
            } else {
                score += 160;
            }
        }
    }

    // 3. POS alignment & entry type
    bool isDeinf = !cand.reason.empty();
    if (isDeinf) {
        score += 380;
        if ((cand.reqPos & POS_VS) && !(cand.reqPos & POS_VS_I)) {
            score += 120;
        }
    }
    if (tokStart >= 0) {
        CoarsePos cpos = ClassifyPos(e, isRendaku, false, isDeinf, rawSub);
        if ((uint8_t)cpos == tokCpos) {
            score += 180;
        }
    }
    if (IsArchaicPos(e.pos)) {
        score -= 380;
    }
    bool isCustomOrPoke = (e.pos.find("Pokémon") != std::string::npos ||
                           e.pos.find("Pokemon") != std::string::npos ||
                           e.pos.find("Custom") != std::string::npos);
    bool isProper = (!isCustomOrPoke &&
                     (e.pos.compare(0, 6, "Name (") == 0 ||
                      e.pos.compare(0, 11, "Proper Name") == 0));
    if (isCustomOrPoke) {
        score += 350;
    } else if (isProper) {
        score -= 220;
    }

    // 4. Frequency rank
    if (e.freq > 0) {
        if (e.freq <= 500) score += 220;
        else if (e.freq <= 2000) score += 170;
        else if (e.freq <= 6000) score += 120;
        else if (e.freq <= 15000) score += 80;
        else if (e.freq <= 40000) score += 40;
        else score += 10;
    }

    score -= 15 * cand.stepCount;
    if (isRendaku) score -= 60;
    return score;
}

void DictionaryEngine::SegmentSpan(const std::vector<uint32_t> &cps, size_t spanStart, size_t spanEnd,
                                   std::vector<SegmentedToken> &outTokens)
{
    outTokens.clear();
    if (spanStart >= spanEnd || spanEnd > cps.size()) return;
    int N = (int)(spanEnd - spanStart);

    struct ParticleGloss { const char *surf; const char *gloss; };
    static const ParticleGloss kParticles[] = {
        {"から", "[from / because]"}, {"まで", "[until / to]"}, {"より", "[than / from]"},
        {"です", "[polite copula]"}, {"ます", "[polite verb]"},
        {"は", "[topic]"}, {"が", "[subject]"}, {"を", "[object]"}, {"に", "[to / at / in]"},
        {"へ", "[toward]"}, {"で", "[at / by / with]"}, {"と", "[and / with / quote]"},
        {"も", "[also / too]"}, {"の", "[of / 's]"}, {"か", "[question]"},
        {"ね", "[right?]"}, {"よ", "[emphasis]"}, {"だ", "[copula]"}, {"な", "[adj / don't]"},
    };

    struct LatticeEdge {
        int endPos;
        CoarsePos cpos;
        int cost;
        bool isParticle;
        bool isRendaku;
        std::string surface;
        std::string particleGloss;
        DictEntry entry;
    };

    std::vector<std::vector<LatticeEdge>> edges((size_t)N);
    for (int i = 0; i < N; ++i) {
        int maxLen = std::min(12, N - i);
        bool hasOneChar = false;
        for (int len = 1; len <= maxLen; ++len) {
            std::string sub = CpsToUtf8(cps, spanStart + (size_t)i, (size_t)len);
            if (len <= 2) {
                for (const auto &pg : kParticles) {
                    if (sub == pg.surf) {
                        LatticeEdge pe;
                        pe.endPos = i + len;
                        pe.cpos = ClassifyPos(DictEntry(), false, true, false, sub);
                        pe.cost = NodeCost(DictEntry(), len, cps[spanStart + (size_t)i], true, false, false);
                        pe.isParticle = true;
                        pe.isRendaku = false;
                        pe.surface = sub;
                        pe.particleGloss = pg.gloss;
                        edges[i].push_back(std::move(pe));
                        if (len == 1) hasOneChar = true;
                        break;
                    }
                }
            }

            auto addBestCandidate = [&](const std::string &qSurf, bool isRendaku) -> bool {
                std::vector<CandidateTerm> cands;
                GenerateDeinflections(qSurf, cands);
                bool foundAny = false;
                LatticeEdge bestEdge;
                bestEdge.cost = 1000000000;
                for (const auto &c : cands) {
                    std::vector<DictEntry> hits;
                    if (!LookupSurface(c.term, hits, 6)) continue;
                    for (auto &h : hits) {
                        if (!c.reason.empty() && !MatchesPosMask(h.pos, c.reqPos)) continue;
                        bool isDeinf = !c.reason.empty();
                        CoarsePos cpCat = ClassifyPos(h, isRendaku, false, isDeinf, sub);
                        if (isRendaku) {
                            CoarsePos baseCat = ClassifyPos(h, false, false, isDeinf, sub);
                            if (baseCat == CPOS_PROPER || baseCat == CPOS_PARTICLE) continue;
                            if (h.pos.find("expression") != std::string::npos ||
                                h.pos.find("Expressions") != std::string::npos) continue;
                        }
                        int sc = NodeCost(h, len, cps[spanStart + (size_t)i], false, isDeinf, isRendaku);
                        if (sc < bestEdge.cost) {
                            std::string prefix;
                            if (isDeinf) prefix = "[" + c.reason + "]";
                            if (isRendaku && h.pos.find("[rendaku]") == std::string::npos) {
                                prefix = prefix.empty() ? "[rendaku]" : (prefix + " [rendaku]");
                            }
                            if (!prefix.empty()) {
                                h.pos = h.pos.empty() ? prefix : (prefix + " " + h.pos);
                            }
                            bestEdge.endPos = i + len;
                            bestEdge.cpos = cpCat;
                            bestEdge.cost = sc;
                            bestEdge.isParticle = false;
                            bestEdge.isRendaku = isRendaku;
                            bestEdge.surface = sub;
                            bestEdge.entry = std::move(h);
                            foundAny = true;
                        }
                    }
                }
                if (foundAny) {
                    edges[i].push_back(std::move(bestEdge));
                    if (len == 1) hasOneChar = true;
                }
                return foundAny;
            };

            bool directHit = addBestCandidate(sub, false);
            if (!directHit && HasKatakana(sub)) {
                std::string hira = KatakanaToHiragana(sub);
                if (hira != sub) directHit = addBestCandidate(hira, false);
            }
            if (!directHit && len >= 2 && i > 0) {
                uint32_t unv = UnvoiceRendaku(cps[spanStart + (size_t)i]);
                if (unv != 0) {
                    std::vector<uint32_t> rCps(cps.begin() + (ptrdiff_t)(spanStart + (size_t)i),
                                               cps.begin() + (ptrdiff_t)(spanStart + (size_t)i + (size_t)len));
                    rCps[0] = unv;
                    std::string rSub = CpsToUtf8(rCps, 0, rCps.size());
                    if (!addBestCandidate(rSub, true) && HasKatakana(rSub)) {
                        std::string rHira = KatakanaToHiragana(rSub);
                        if (rHira != rSub) addBestCandidate(rHira, true);
                    }
                }
            }
        }
        if (!hasOneChar) {
            LatticeEdge unk;
            unk.endPos = i + 1;
            unk.cpos = CPOS_UNK;
            unk.cost = 260;
            unk.isParticle = false;
            unk.isRendaku = false;
            unk.surface = CpsToUtf8(cps, spanStart + (size_t)i, 1);
            edges[i].push_back(std::move(unk));
        }
    }

    const int INF = 1000000000;
    std::vector<std::vector<int>> dp((size_t)N + 1, std::vector<int>(CPOS_COUNT, INF));
    struct BackPtr { int prevPos; int prevCpos; int edgeIdx; };
    std::vector<std::vector<BackPtr>> bp((size_t)N + 1, std::vector<BackPtr>(CPOS_COUNT, {-1, -1, -1}));
    dp[0][CPOS_BOS] = 0;

    for (int i = 0; i < N; ++i) {
        for (int pc = 0; pc < CPOS_COUNT; ++pc) {
            if (dp[i][pc] >= INF) continue;
            for (int ei = 0; ei < (int)edges[i].size(); ++ei) {
                const LatticeEdge &ed = edges[i][ei];
                int candCost = dp[i][pc] + TransCost((CoarsePos)pc, ed.cpos) + ed.cost;
                if (candCost < dp[ed.endPos][ed.cpos]) {
                    dp[ed.endPos][ed.cpos] = candCost;
                    bp[ed.endPos][ed.cpos] = {i, pc, ei};
                }
            }
        }
    }

    int bestC = 0;
    for (int c = 1; c < CPOS_COUNT; ++c) {
        if (dp[N][c] < dp[N][bestC]) bestC = c;
    }

    int curPos = N, curC = bestC;
    while (curPos > 0 && curC >= 0) {
        BackPtr b = bp[curPos][curC];
        if (b.prevPos < 0) break;
        LatticeEdge &ed = edges[b.prevPos][b.edgeIdx];
        SegmentedToken tok;
        tok.start = (int)spanStart + b.prevPos;
        tok.end = (int)spanStart + ed.endPos;
        tok.cpos = (uint8_t)ed.cpos;
        tok.isParticle = ed.isParticle;
        tok.isRendaku = ed.isRendaku;
        tok.surface = std::move(ed.surface);
        tok.particleGloss = std::move(ed.particleGloss);
        tok.entry = std::move(ed.entry);
        outTokens.push_back(std::move(tok));
        curPos = b.prevPos;
        curC = b.prevCpos;
    }
    std::reverse(outTokens.begin(), outTokens.end());
}

bool DictionaryEngine::LookupWordAt(const std::string &lineUtf8, int charIdx,
                                    std::vector<DictEntry> &outEntries,
                                    bool snapToWordStart)
{
    outEntries.clear();
    std::vector<uint32_t> cps = Utf8ToCps(lineUtf8);
    if (cps.empty()) return false;
    if (charIdx < 0) charIdx = 0;
    if (charIdx >= (int)cps.size()) charIdx = (int)cps.size() - 1;

    // 1. Run Viterbi segmentation over the Japanese span containing charIdx
    int tokStart = -1, tokEnd = -1;
    uint8_t tokCpos = CPOS_UNK;
    if (IsJapaneseChar(cps[charIdx])) {
        size_t sStart = (size_t)charIdx;
        while (sStart > 0 && IsJapaneseChar(cps[sStart - 1]) && ((size_t)charIdx - sStart) < 24) {
            --sStart;
        }
        size_t sEnd = (size_t)charIdx + 1;
        while (sEnd < cps.size() && IsJapaneseChar(cps[sEnd]) && (sEnd - sStart) < 48) {
            ++sEnd;
        }
        std::vector<SegmentedToken> tokens;
        SegmentSpan(cps, sStart, sEnd, tokens);
        for (const auto &tok : tokens) {
            if (tok.start <= charIdx && charIdx < tok.end) {
                tokStart = tok.start;
                tokEnd = tok.end;
                tokCpos = tok.cpos;
                break;
            }
        }
    }

    struct RankedEntry {
        int score;
        DictEntry entry;
    };
    std::vector<RankedEntry> ranked;
    std::unordered_map<std::string, size_t> seenIdx;

    auto scanStartPos = [&](int pos) {
        int maxLen = std::min(16, (int)(cps.size() - pos));
        for (int len = maxLen; len >= 1; --len) {
            std::string sub = CpsToUtf8(cps, (size_t)pos, (size_t)len);
            if (sub.size() > 120) continue;

            auto trySurface = [&](const std::string &qSurf, const char *extraTag, bool isRendaku) -> bool {
                std::vector<CandidateTerm> cands;
                GenerateDeinflections(qSurf, cands);
                bool anyHit = false;
                for (const auto &c : cands) {
                    std::vector<DictEntry> hits;
                    if (LookupSurface(c.term, hits, 64)) {
                        for (auto &h : hits) {
                            if (!c.reason.empty() && !MatchesPosMask(h.pos, c.reqPos)) continue;
                            anyHit = true;
                            int sc = ScoreLookupEntry(h, sub, qSurf, c, isRendaku,
                                                      pos, len, charIdx,
                                                      tokStart, tokEnd, tokCpos,
                                                      snapToWordStart);
                            std::string key = h.headword + "|" + h.reading;
                            auto it = seenIdx.find(key);
                            if (it != seenIdx.end()) {
                                if (sc <= ranked[it->second].score) continue;
                            }
                            h.matchedSurface = sub;
                            h.contextText = lineUtf8;
                            std::string prefix;
                            if (!c.reason.empty()) {
                                prefix = "[" + c.reason + "]";
                            }
                            if (extraTag && *extraTag) {
                                std::string tagStr = std::string("[") + extraTag + "]";
                                if (h.pos.find(tagStr) == std::string::npos) {
                                    prefix = prefix.empty() ? tagStr : (prefix + " " + tagStr);
                                }
                            }
                            if (!prefix.empty()) {
                                h.pos = h.pos.empty() ? prefix : (prefix + " " + h.pos);
                            }
                            if (it != seenIdx.end()) {
                                ranked[it->second].score = sc;
                                ranked[it->second].entry = std::move(h);
                            } else {
                                seenIdx[key] = ranked.size();
                                ranked.push_back({sc, std::move(h)});
                            }
                        }
                    }
                }
                return anyHit;
            };

            bool directHit = trySurface(sub, nullptr, false);
            if (HasKatakana(sub)) {
                std::string hira = KatakanaToHiragana(sub);
                if (hira != sub) {
                    if (trySurface(hira, nullptr, false)) directHit = true;
                }
            }
            if (!directHit && len >= 2) {
                uint32_t unv = UnvoiceRendaku(cps[pos]);
                if (unv != 0) {
                    std::vector<uint32_t> rCps(cps.begin() + pos, cps.begin() + pos + len);
                    rCps[0] = unv;
                    std::string rSub = CpsToUtf8(rCps, 0, rCps.size());
                    trySurface(rSub, "rendaku", true);
                    if (HasKatakana(rSub)) {
                        std::string rHira = KatakanaToHiragana(rSub);
                        if (rHira != rSub) trySurface(rHira, "rendaku", true);
                    }
                }
            }

            if (len >= 2 && len <= 12) {
                std::vector<int> candIdx;
                for (int k = 1; k < len; ++k) {
                    if (LargeToSmallKana(cps[pos + k]) != 0) candIdx.push_back(k);
                }
                if (!candIdx.empty()) {
                    std::vector<uint32_t> subCps(cps.begin() + pos, cps.begin() + pos + len);
                    auto tryVar = [&](const std::vector<uint32_t> &vCps) {
                        std::string vSub = CpsToUtf8(vCps, 0, vCps.size());
                        trySurface(vSub, nullptr, false);
                        if (HasKatakana(vSub)) {
                            std::string vHira = KatakanaToHiragana(vSub);
                            if (vHira != vSub) trySurface(vHira, nullptr, false);
                        }
                    };
                    for (size_t i = 0; i < candIdx.size(); ++i) {
                        int k = candIdx[i];
                        uint32_t orig = subCps[k];
                        subCps[k] = LargeToSmallKana(orig);
                        tryVar(subCps);
                        subCps[k] = orig;
                    }
                    if (len <= 10 && candIdx.size() >= 2) {
                        int pairs = 0;
                        for (size_t i = 0; i < candIdx.size() && pairs < 15; ++i) {
                            for (size_t j = i + 1; j < candIdx.size() && pairs < 15; ++j) {
                                int k1 = candIdx[i], k2 = candIdx[j];
                                uint32_t o1 = subCps[k1], o2 = subCps[k2];
                                subCps[k1] = LargeToSmallKana(o1);
                                subCps[k2] = LargeToSmallKana(o2);
                                tryVar(subCps);
                                subCps[k1] = o1;
                                subCps[k2] = o2;
                                ++pairs;
                            }
                        }
                    }
                }
            }
        }
    };

    if (snapToWordStart && tokStart >= 0 && tokStart != charIdx) {
        scanStartPos(tokStart);
    }
    scanStartPos(charIdx);

    if (ranked.empty()) {
        if (!snapToWordStart && tokStart >= 0 && tokStart != charIdx) {
            scanStartPos(tokStart);
        }
    }
    if (ranked.empty()) {
        int fallbacks[2] = {std::max(0, charIdx - 1), std::min((int)cps.size() - 1, charIdx + 1)};
        for (int fPos : fallbacks) {
            if (fPos != charIdx && fPos != tokStart) {
                scanStartPos(fPos);
                if (!ranked.empty()) break;
            }
        }
    }

    std::stable_sort(ranked.begin(), ranked.end(),
                     [](const RankedEntry &a, const RankedEntry &b) {
                         return a.score > b.score;
                     });
    const size_t maxWordEntries = 24;
    for (size_t i = 0; i < ranked.size() && i < maxWordEntries; ++i) {
        outEntries.push_back(std::move(ranked[i].entry));
    }

    // Also append Kanji breakdown for kanji characters in the matched surface (or under cursor)
    std::string targetForKanji = outEntries.empty() ? CpsToUtf8(cps, (size_t)charIdx, 1) : outEntries[0].matchedSurface;
    for (uint32_t cp : Utf8ToCps(targetForKanji)) {
        if (IsKanji(cp)) {
            DictEntry ke;
            if (LookupKanji(cp, ke)) {
                ke.contextText = lineUtf8;
                outEntries.push_back(std::move(ke));
            }
        }
    }

    if (outEntries.empty()) {
        DictEntry nf;
        nf.headword = CpsToUtf8(cps, (size_t)charIdx, 1);
        nf.matchedSurface = nf.headword;
        nf.contextText = lineUtf8;
        nf.pos = "No offline match";
        nf.wrappedLines = WrapPopupLines("OCR: " + lineUtf8 + "\nNo dictionary entry found.", 38);
        nf.found = false;
        outEntries.push_back(std::move(nf));
    }
    return true;
}

bool DictionaryEngine::GlossRegion(const std::vector<std::string> &linesUtf8,
                                   std::vector<DictEntry> &outEntries)
{
    outEntries.clear();
    std::string fullText;
    for (size_t i = 0; i < linesUtf8.size(); ++i) {
        if (i > 0) fullText += " ";
        fullText += linesUtf8[i];
    }

    std::vector<DictEntry> vocabEntries;
    std::unordered_set<std::string> seenHw;
    std::string glossBody = "── OCR Text ──\n" + fullText + "\n── Word Gloss ──\n";

    for (const std::string &line : linesUtf8) {
        std::vector<uint32_t> cps = Utf8ToCps(line);
        size_t pos = 0;
        while (pos < cps.size()) {
            if (!IsJapaneseChar(cps[pos])) {
                ++pos;
                continue;
            }
            size_t spanEnd = pos;
            while (spanEnd < cps.size() && IsJapaneseChar(cps[spanEnd]) && (spanEnd - pos) < 64) {
                ++spanEnd;
            }
            std::vector<SegmentedToken> chosen;
            SegmentSpan(cps, pos, spanEnd, chosen);

            for (size_t ti = 0; ti < chosen.size(); ++ti) {
                const SegmentedToken &ed = chosen[ti];
                if (ed.cpos == CPOS_UNK) continue;
                if (ed.isParticle) {
                    glossBody += "• " + ed.surface + ": " + ed.particleGloss + "\n";
                    continue;
                }
                DictEntry best = ed.entry;
                std::string surf = ed.surface;
                // Merge trailing な onto na-adjective if the next token is the 1-char particle な
                if (ed.cpos == CPOS_ADJ_NA && ti + 1 < chosen.size() &&
                    chosen[ti + 1].isParticle && chosen[ti + 1].surface == "な") {
                    surf += "な";
                    ++ti;
                }
                best.matchedSurface = surf;
                best.contextText = fullText;
                std::string firstGloss = best.wrappedLines.empty() ? "" : best.wrappedLines[0];
                if (firstGloss.size() > 48) firstGloss = firstGloss.substr(0, 45) + "...";
                glossBody += "• " + surf;
                if (!best.reading.empty() && best.reading != surf) glossBody += " [" + best.reading + "]";
                glossBody += ": " + firstGloss + "\n";

                std::string key = best.headword + "|" + best.reading;
                if (seenHw.insert(key).second) {
                    vocabEntries.push_back(std::move(best));
                }
            }

            pos = spanEnd;
        }
    }

    DictEntry summary;
    summary.headword = "Selection Translation";
    summary.matchedSurface = fullText;
    summary.contextText = fullText;
    summary.pos = "Offline Word-by-Word Gloss (L/R for Vocab)";
    summary.wrappedLines = WrapPopupLines(glossBody, 38);
    summary.found = !vocabEntries.empty();
    outEntries.push_back(std::move(summary));

    for (auto &v : vocabEntries) {
        outEntries.push_back(std::move(v));
    }
    return true;
}

static std::string ExtractCleanKanjiReading(const KanjiDetails &kd)
{
    auto cleanOne = [](const std::string &raw) -> std::string {
        // Take first comma/space separated item
        std::string item;
        for (char ch : raw) {
            if (ch == ',' || ch == ' ' || ch == ';') {
                if (!item.empty()) break;
                continue;
            }
            item.push_back(ch);
        }
        // Strip okurigana marker ('.') and prefix/suffix '-'
        std::string stripped;
        for (char ch : item) {
            if (ch == '.') break;
            if (ch == '-') continue;
            stripped.push_back(ch);
        }
        return KatakanaToHiragana(stripped);
    };
    if (!kd.kunReadings.empty()) {
        std::string r = cleanOne(kd.kunReadings);
        if (!r.empty()) return r;
    }
    if (!kd.onReadings.empty()) {
        std::string r = cleanOne(kd.onReadings);
        if (!r.empty()) return r;
    }
    return "";
}

void DictionaryEngine::AnnotateLineFurigana(const std::string &lineUtf8,
                                            std::vector<FuriganaSpan> &outSpans)
{
    outSpans.clear();
    if (lineUtf8.empty()) return;

    std::vector<uint32_t> cps = Utf8ToCps(lineUtf8);
    bool hasAnyKanji = false;
    for (uint32_t cp : cps) {
        if (IsKanji(cp)) { hasAnyKanji = true; break; }
    }
    if (!hasAnyKanji) return;

    std::vector<bool> covered(cps.size(), false);
    auto toHiraCps = [](const std::string &s) -> std::vector<uint32_t> {
        return Utf8ToCps(KatakanaToHiragana(s));
    };

    size_t pos = 0;
    while (pos < cps.size()) {
        if (!IsJapaneseChar(cps[pos])) {
            ++pos;
            continue;
        }
        size_t spanEnd = pos;
        while (spanEnd < cps.size() && IsJapaneseChar(cps[spanEnd]) && (spanEnd - pos) < 64) {
            ++spanEnd;
        }
        std::vector<SegmentedToken> tokens;
        SegmentSpan(cps, pos, spanEnd, tokens);

        for (const SegmentedToken &tok : tokens) {
            if (tok.cpos == CPOS_UNK || tok.isParticle) continue;
            int firstK = -1, lastK = -1;
            for (int k = tok.start; k < tok.end; ++k) {
                if (IsKanji(cps[k])) {
                    if (firstK < 0) firstK = k;
                    lastK = k;
                }
            }
            if (firstK < 0) continue;

            std::string rawReading = tok.entry.reading;
            std::string rawHeadword = tok.entry.headword;
            if (rawReading.empty()) {
                std::vector<DictEntry> ents;
                if (LookupWordAt(lineUtf8, tok.start, ents, false) && !ents.empty()) {
                    rawReading = ents[0].reading;
                    rawHeadword = ents[0].headword;
                }
            }
            if (rawReading.empty()) continue;

            std::vector<uint32_t> rCps = toHiraCps(rawReading);
            // Strip matching leading kana (e.g. お話 -> はなし)
            int leadKana = firstK - tok.start;
            int rStart = 0;
            for (int i = 0; i < leadKana && rStart < (int)rCps.size(); ++i) {
                uint32_t surfH = Utf8ToCps(KatakanaToHiragana(CpsToUtf8(cps, tok.start + i, 1)))[0];
                if (rCps[rStart] == surfH) ++rStart;
                else break;
            }

            // Strip trailing okurigana using either surface match or headword trailing kana count
            int rEnd = (int)rCps.size();
            int surfTrail = tok.end - 1 - lastK;
            bool strippedTrail = false;
            if (surfTrail > 0 && rEnd - rStart > surfTrail) {
                bool exact = true;
                for (int i = 0; i < surfTrail; ++i) {
                    uint32_t surfH = Utf8ToCps(KatakanaToHiragana(CpsToUtf8(cps, tok.end - 1 - i, 1)))[0];
                    if (rCps[rEnd - 1 - i] != surfH) { exact = false; break; }
                }
                if (exact) {
                    rEnd -= surfTrail;
                    strippedTrail = true;
                }
            }
            if (!strippedTrail && !rawHeadword.empty()) {
                std::vector<uint32_t> hwCps = toHiraCps(rawHeadword);
                int hwLastK = -1;
                for (int i = 0; i < (int)hwCps.size(); ++i) {
                    if (IsKanji(hwCps[i])) hwLastK = i;
                }
                int hwTrail = (hwLastK >= 0) ? ((int)hwCps.size() - 1 - hwLastK) : 0;
                if (hwTrail > 0 && rEnd - rStart > hwTrail) {
                    bool hwMatch = true;
                    for (int i = 0; i < hwTrail; ++i) {
                        if (rCps[rEnd - 1 - i] != hwCps[hwCps.size() - 1 - i]) {
                            hwMatch = false;
                            break;
                        }
                    }
                    if (hwMatch) rEnd -= hwTrail;
                }
            }

            if (rEnd > rStart) {
                FuriganaSpan fs;
                fs.charStart = firstK;
                fs.charEnd = lastK + 1;
                fs.reading = CpsToUtf8(rCps, rStart, rEnd - rStart);
                if (!fs.reading.empty()) {
                    outSpans.push_back(std::move(fs));
                    for (int k = firstK; k <= lastK; ++k) covered[k] = true;
                }
            }
        }
        pos = spanEnd;
    }

    // Fallback for any uncovered kanji via kanjidic2
    for (size_t i = 0; i < cps.size(); ++i) {
        if (covered[i] || !IsKanji(cps[i])) continue;
        KanjiDetails kd;
        if (LookupKanjiDetails(cps[i], kd)) {
            std::string kr = ExtractCleanKanjiReading(kd);
            if (!kr.empty()) {
                FuriganaSpan fs;
                fs.charStart = (int)i;
                fs.charEnd = (int)i + 1;
                fs.reading = std::move(kr);
                outSpans.push_back(std::move(fs));
                covered[i] = true;
            }
        }
    }
}

} // namespace OfflineDict
