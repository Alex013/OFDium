#include "model.h"

#include <algorithm>
#include <cctype>

namespace ofdium::model {

void PageIR::add_fallback(std::string_view reason_value)
{
    std::string reason(reason_value);
    if (std::find(fallback_reasons.begin(), fallback_reasons.end(), reason) == fallback_reasons.end()) {
        fallback_reasons.push_back(std::move(reason));
    }
}

void PageIR::add_warning(std::string_view code, std::string message)
{
    const std::string code_str(code);
    for (const PageWarning& w : warnings) {
        if (w.code == code_str && w.message == message) {
            return;
        }
    }
    warnings.push_back(PageWarning{code_str, std::move(message)});
}

void PageIR::add_font_usage(std::string name, std::string strategy)
{
    for (const FontUsage& usage : font_usages) {
        if (usage.name == name && usage.strategy == strategy) {
            return;
        }
    }
    font_usages.push_back(FontUsage{std::move(name), std::move(strategy)});
}

bool PageIR::can_push_op()
{
    if (op_limit > 0 && z_order.size() >= static_cast<size_t>(op_limit)) {
        budget_exceeded = true;
        return false;
    }
    return true;
}

void PageIR::push_path(PathOp&& op)
{
    if (!can_push_op()) return;
    const uint32_t index = static_cast<uint32_t>(paths.size());
    paths.push_back(std::move(op));
    z_order.push_back(OpRef{OpKind::Path, index});
    counts.paths++;
    if (paths.back().fill) counts.fills++;
    if (paths.back().stroke) counts.strokes++;
}

void PageIR::push_text(TextOp&& op)
{
    if (!can_push_op()) return;
    const uint32_t index = static_cast<uint32_t>(texts.size());
    texts.push_back(std::move(op));
    z_order.push_back(OpRef{OpKind::Text, index});
    counts.texts++;
    counts.glyphs += static_cast<uint32_t>(texts.back().glyphs.size());
    if (texts.back().stroke) counts.stroke_texts++;
}

void PageIR::push_image(ImageOp&& op)
{
    if (!can_push_op()) return;
    const uint32_t index = static_cast<uint32_t>(images.size());
    images.push_back(std::move(op));
    z_order.push_back(OpRef{OpKind::Image, index});
    counts.images++;
}

void PageIR::push_shading(ShadingOp&& op)
{
    if (!can_push_op()) return;
    const uint32_t index = static_cast<uint32_t>(shadings.size());
    shadings.push_back(std::move(op));
    z_order.push_back(OpRef{OpKind::Shading, index});
    counts.shadings++;
}

namespace {

std::string sanitize_utf8_lossy(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        int n = 0;
        if (c >= 0xF0 && c <= 0xF4) {
            n = 4;
        }
        else if (c >= 0xE0 && c <= 0xEF) {
            n = 3;
        }
        else if (c >= 0xC2 && c <= 0xDF) {
            n = 2;
        }
        bool ok = n > 0 && i + static_cast<size_t>(n) <= s.size();
        if (ok) {
            for (int k = 1; k < n; ++k) {
                if ((static_cast<unsigned char>(s[i + static_cast<size_t>(k)]) & 0xC0) != 0x80) {
                    ok = false;
                    break;
                }
            }
        }
        if (ok) {
            out.append(s, i, static_cast<size_t>(n));
            i += static_cast<size_t>(n);
        }
        else {
            out += "\xEF\xBF\xBD";
            ++i;
        }
    }
    return out;
}

}  // namespace

void canonicalize_font(std::string& name, bool& bold, bool& italic)
{
    name = sanitize_utf8_lossy(name);
    // 去掉 PDF 子集前缀 "ABCDEF+"（6 个大写字母 + '+'）。
    if (name.size() > 7 && name[6] == '+') {
        bool prefix_ok = true;
        for (int i = 0; i < 6; ++i) {
            const char c = name[static_cast<size_t>(i)];
            if (c < 'A' || c > 'Z') {
                prefix_ok = false;
                break;
            }
        }
        if (prefix_ok) {
            name = name.substr(7);
        }
    }

    std::string base = name;
    const size_t comma = base.rfind(',');
    if (comma != std::string::npos) {
        const std::string tail = base.substr(comma + 1);
        std::string lower_tail;
        for (const char c : tail) {
            lower_tail.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (lower_tail == "bold" || lower_tail == "italic" || lower_tail == "bolditalic" ||
            lower_tail == "bold italic" || lower_tail == "regular") {
            base = base.substr(0, comma);
            if (lower_tail.find("bold") != std::string::npos) bold = true;
            if (lower_tail.find("italic") != std::string::npos) italic = true;
        }
    }

    std::string lower;
    for (const char c : base) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }

    struct Alias {
        const char* key;
        const char* family;
        bool bold;
        bool italic;
    };
    static const Alias kAliases[] = {
        {"arialmt", "Arial", false, false},
        {"arial", "Arial", false, false},
        {"arial-boldmt", "Arial", true, false},
        {"arial-bold", "Arial", true, false},
        {"arial-italicmt", "Arial", false, true},
        {"arial-italic", "Arial", false, true},
        {"arial-bolditalicmt", "Arial", true, true},
        {"arial-bolditalic", "Arial", true, true},
        {"calibri", "Calibri", false, false},
        {"calibri-bold", "Calibri", true, false},
        {"calibri-italic", "Calibri", false, true},
        {"calibri-bolditalic", "Calibri", true, true},
        {"calibri-light", "Calibri Light", false, false},
        {"calibri light", "Calibri Light", false, false},
        {"timesnewromanpsmt", "Times New Roman", false, false},
        {"timesnewroman", "Times New Roman", false, false},
        {"timesnewromanps-boldmt", "Times New Roman", true, false},
        {"timesnewromanps-italicmt", "Times New Roman", false, true},
        {"timesnewromanps-bolditalicmt", "Times New Roman", true, true},
        {"couriernewpsmt", "Courier New", false, false},
        {"couriernew", "Courier New", false, false},
        {"simsun", "SimSun", false, false},
        {"nsimsun", "NSimSun", false, false},
        {"宋体", "SimSun", false, false},
        {"simhei", "SimHei", false, false},
        {"黑体", "SimHei", false, false},
        {"kaiti", "KaiTi", false, false},
        {"simkai", "KaiTi", false, false},
        {"楷体", "KaiTi", false, false},
        {"fangsong", "FangSong", false, false},
        {"simfang", "FangSong", false, false},
        {"仿宋", "FangSong", false, false},
        {"microsoftyahei", "Microsoft YaHei", false, false},
        {"microsoftyahei-bold", "Microsoft YaHei", true, false},
        {"microsoft yahei", "Microsoft YaHei", false, false},
        {"microsoft yahei bold", "Microsoft YaHei", true, false},
        {"microsoftyaheiui", "Microsoft YaHei UI", false, false},
        {"microsoftyaheiui-bold", "Microsoft YaHei UI", true, false},
        {"微软雅黑", "Microsoft YaHei", false, false},
        {"微软雅黑,bold", "Microsoft YaHei", true, false},
        {"dengxian", "DengXian", false, false},
        {"等线", "DengXian", false, false},
        {"pmingliu", "PMingLiU", false, false},
        {"wingdings 3", "Wingdings 3", false, false},
        {"wingdings3", "Wingdings 3", false, false},
        {"stsong", "STSong", false, false},
        {"stsong-light", "STSong", false, false},
        {"stkaiti", "STKaiti", false, false},
        {"stfangsong", "STFangsong", false, false},
        {"stzhongsong", "STZhongsong", false, false},
        {"pingfangsc", "PingFang SC", false, false},
        {"pingfang sc", "PingFang SC", false, false},
        {"songti sc", "Songti SC", false, false},
        {"heiti sc", "Heiti SC", false, false},
        {"youyuan", "YouYuan", false, false},
        {"lisu", "LiSu", false, false},
    };
    for (const Alias& a : kAliases) {
        if (lower == a.key) {
            name = a.family;
            bold = bold || a.bold;
            italic = italic || a.italic;
            return;
        }
    }
    name = base;
}

}  // namespace ofdium::model
