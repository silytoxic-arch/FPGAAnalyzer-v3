#include "report/problem_descriptions.h"
#include "analysis/standard_profiles.h"
#include <algorithm>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <iconv.h>
#endif
#include <optional>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace fpga::report {
namespace {
struct Utf8Scalar { std::uint32_t value; std::size_t bytes; bool valid; };
Utf8Scalar scalar(std::string_view text, std::size_t at) {
    const auto first = static_cast<unsigned char>(text[at]);
    if (first < 0x80) return {first, 1, true};
    const std::size_t size = first >= 0xc2 && first <= 0xdf ? 2 :
        first >= 0xe0 && first <= 0xef ? 3 : first >= 0xf0 && first <= 0xf4 ? 4 : 0;
    if (!size || size > text.size() - at) return {0xfffd, 1, false};
    std::uint32_t value = first & (0x7f >> size);
    for (std::size_t n = 1; n < size; ++n) {
        const auto next = static_cast<unsigned char>(text[at + n]);
        if ((next & 0xc0) != 0x80) return {0xfffd, 1, false};
        value = (value << 6) | (next & 0x3f);
    }
    const std::uint32_t minimum = size == 2 ? 0x80 : size == 3 ? 0x800 : 0x10000;
    if (value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
        return {0xfffd, 1, false};
    return {value, size, true};
}
bool validUtf8(std::string_view text) {
    for (std::size_t at = 0; at < text.size();) {
        const auto next = scalar(text, at);
        if (!next.valid) return false;
        at += next.bytes;
    }
    return true;
}
std::optional<std::string> legacySourceUtf8(std::string_view text) {
#ifdef _WIN32
    if (text.empty()) return std::string{};
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) return std::nullopt;
    const auto inputLen = static_cast<int>(text.size());
    constexpr UINT kCodePageGb18030 = 54936;
    constexpr UINT kCodePageGbk = 936;
    UINT codePage = kCodePageGb18030;
    int wideLen = MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, text.data(), inputLen, nullptr, 0);
    if (wideLen <= 0 && GetLastError() == ERROR_INVALID_PARAMETER) {
        codePage = kCodePageGbk;
        wideLen = MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, text.data(), inputLen, nullptr, 0);
    }
    if (wideLen <= 0) return std::nullopt;
    std::wstring wide(static_cast<std::size_t>(wideLen), L'\0');
    if (MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, text.data(), inputLen, wide.data(), wideLen) != wideLen) {
        return std::nullopt;
    }
    const int utf8Len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), wideLen, nullptr, 0, nullptr, nullptr);
    if (utf8Len <= 0) return std::nullopt;
    std::string result(static_cast<std::size_t>(utf8Len), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), wideLen, result.data(), utf8Len, nullptr, nullptr) != utf8Len) {
        return std::nullopt;
    }
    if (!validUtf8(result)) return std::nullopt;
    return result;
#else
    auto converter = iconv_open("UTF-8", "GB18030");
    if (converter == reinterpret_cast<iconv_t>(-1)) return std::nullopt;
    std::string result(text.size() * 4 + 16, '\0');
    char* input = const_cast<char*>(text.data());
    char* output = result.data();
    auto remainingInput = text.size(), remainingOutput = result.size();
    const auto status = iconv(converter, &input, &remainingInput, &output, &remainingOutput);
    iconv_close(converter);
    if (status == static_cast<std::size_t>(-1) || remainingInput != 0) return std::nullopt;
    result.resize(result.size() - remainingOutput);
    if (!validUtf8(result)) return std::nullopt;
    return result;
#endif
}
std::string xml(std::string_view text) {
    std::string result;
    for (std::size_t at = 0; at < text.size();) {
        const auto next = scalar(text, at);
        const auto c = next.value;
        const bool allowed = c == 9 || c == 10 || c == 13 ||
            (c >= 0x20 && c <= 0xd7ff) || (c >= 0xe000 && c <= 0xfffd) ||
            (c >= 0x10000 && c <= 0x10ffff);
        if (!next.valid || !allowed) result += "\xef\xbf\xbd";
        else if (c == '&') result += "&amp;";
        else if (c == '<') result += "&lt;";
        else if (c == '>') result += "&gt;";
        else if (c == '"') result += "&quot;";
        else result.append(text.substr(at, next.bytes));
        at += next.bytes;
    }
    return result;
}
std::string unifiedRunPr() {
    // 统一格式：中文字体 宋体，西文字体 Times New Roman，常规，五号（10.5pt = 21 half-points）
    return "<w:rPr><w:rFonts w:ascii=\"Times New Roman\" w:hAnsi=\"Times New Roman\" "
           "w:cs=\"Times New Roman\" w:eastAsia=\"宋体\"/><w:sz w:val=\"21\"/><w:szCs w:val=\"21\"/></w:rPr>";
}
std::string paragraph(std::string_view text, bool /*bold*/=false, bool code=false, bool keep=false) {
    return "<w:p><w:pPr>"+std::string(keep?"<w:keepNext/>":"")+"<w:spacing w:after=\"80\" w:line=\"276\" w:lineRule=\"auto\"/>"+
        (code?"<w:ind w:left=\"360\"/>":"")+"</w:pPr><w:r>"+unifiedRunPr()+
        "<w:t xml:space=\"preserve\">"+xml(text)+"</w:t></w:r></w:p>";
}
std::uint32_t crc(std::string_view text) {
    std::uint32_t value=~0U;
    for(unsigned char c:text){value^=c;for(int b=0;b<8;++b)value=(value>>1)^(0xedb88320U & (0U-(value&1)));}
    return ~value;
}
void word(std::ostream& out,std::uint32_t n,int size) {for(int i=0;i<size;++i)out.put(static_cast<char>((n>>(i*8))&255));}
void zip(std::ostream& out,const std::vector<std::pair<std::string,std::string>>& files) {
    // Stored ZIP entries avoid any runtime platform, Office, or compression dependency.
    struct Entry { std::string name; std::uint32_t crc,size,offset; };
    std::vector<Entry> entries;std::uint64_t cursor=0;
    for(const auto& [name,data]:files) {
        if(data.size()>std::numeric_limits<std::uint32_t>::max() || cursor+data.size()+name.size()+30>0xffffffffULL)
            throw std::length_error("问题描述超过 DOCX 容量限制");
        entries.push_back({name,crc(data),static_cast<std::uint32_t>(data.size()),static_cast<std::uint32_t>(cursor)});
        const auto& e=entries.back();word(out,0x04034b50,4);word(out,20,2);word(out,0x800,2);word(out,0,2);word(out,0,2);word(out,33,2);
        word(out,e.crc,4);word(out,e.size,4);word(out,e.size,4);word(out,name.size(),2);word(out,0,2);out<<name<<data;cursor+=30+name.size()+data.size();
    }
    const auto start=cursor;
    for(const auto& e:entries){word(out,0x02014b50,4);word(out,20,2);word(out,20,2);word(out,0x800,2);word(out,0,2);word(out,0,2);word(out,33,2);word(out,e.crc,4);word(out,e.size,4);word(out,e.size,4);word(out,e.name.size(),2);word(out,0,2);word(out,0,2);word(out,0,2);word(out,0,2);word(out,0,4);word(out,e.offset,4);out<<e.name;cursor+=46+e.name.size();}
    word(out,0x06054b50,4);word(out,0,2);word(out,0,2);word(out,entries.size(),2);word(out,entries.size(),2);word(out,cursor-start,4);word(out,start,4);word(out,0,2);
}
struct Group {std::string clause;std::map<std::filesystem::path,std::set<std::size_t>> files;};
std::string pathText(const std::filesystem::path& path) {const auto u=path.generic_u8string();return {u.begin(),u.end()};}
}
void writeProblemDescriptions(const analysis::AnalysisResult& result,std::span<const std::size_t> selected,std::ostream& out) {
    if(selected.empty())throw std::invalid_argument("请先勾选需要导出的问题");
    // Sort by official numeric rule components instead of lexicographic R-10 before R-2.
    using Key=std::tuple<std::string,char,int,int>;
    std::map<Key,Group> groups;
    for(auto i:selected) {
        if(i>=result.violations.size())throw std::out_of_range("无效的问题选择");
        const auto& v=result.violations[i];const auto id=analysis::standardRuleDisplayId(v.ruleId);
        const auto detail=analysis::findStandardRuleDetail(v.ruleId);
        if(!detail)throw std::invalid_argument("只能导出标准规则问题描述");
        const auto dash=id.find('-',2);int chapter=0,item=0;
        if(dash!=std::string::npos){chapter=std::stoi(id.substr(2,dash-2));item=std::stoi(id.substr(dash+1));}
        const auto standard=v.ruleId.starts_with("GJB10157.")?"GJB-10157":"GJB-9765";
        auto& group=groups[{standard,id[0]=='R'?'0':'1',chapter,item}];group.clause=v.ruleId;group.files[v.file.lexically_normal()].insert(v.line);
    }
    std::string body;
    // M3-B05: Display completeness status & warning prominently on page 1 of DOCX!
    if (!result.completeness.complete || !result.completeness.eligibleForProjectGate) {
        const auto stName = analysis::completenessStatusName(result.completeness.status);
        body += paragraph(
            "【分析完整性警示】当前报告基于非完整或受限范围分析结果（status=" +
            std::string(stName) + "，scope=" + result.completeness.scope +
            "），不可作为最终质量放行依据。",
            true, false, true);
        for (const auto& r : result.completeness.reasons) {
            body += paragraph("  - [" + r.stage + "/" + r.code + "] " + r.affectedScope + "：" + r.detail);
        }
        body += paragraph("");
    }
    body += "<w:tbl><w:tblPr><w:tblW w:w=\"9026\" w:type=\"dxa\"/><w:tblBorders>";
    for(auto edge:{"top","left","bottom","right","insideH","insideV"})body+="<w:"+std::string(edge)+" w:val=\"single\" w:sz=\"6\" w:color=\"000000\"/>";
    body+="</w:tblBorders><w:tblLayout w:type=\"fixed\"/><w:tblCellMar><w:top w:w=\"120\" w:type=\"dxa\"/><w:left w:w=\"160\" w:type=\"dxa\"/><w:bottom w:w=\"120\" w:type=\"dxa\"/><w:right w:w=\"160\" w:type=\"dxa\"/></w:tblCellMar></w:tblPr><w:tblGrid><w:gridCol w:w=\"9026\"/></w:tblGrid><w:tr><w:trPr><w:tblHeader/></w:trPr><w:tc><w:tcPr><w:tcW w:w=\"9026\" w:type=\"dxa\"/></w:tcPr><w:p><w:pPr><w:jc w:val=\"center\"/></w:pPr><w:r>"+unifiedRunPr()+"<w:t>问题描述</w:t></w:r></w:p></w:tc></w:tr>";
    for(const auto& [key,group]:groups) {
        const auto id=analysis::standardRuleDisplayId(group.clause);const auto detail=analysis::findStandardRuleDetail(group.clause);
        const bool verilog=group.clause.starts_with("GJB10157.");
        const std::string title=verilog?"《军用可编程逻辑器件软件 Verilog 语言编程安全子集》":"《军用可编程逻辑器件软件编程语言安全子集—VHDL语言篇》";
        body+="<w:tr><w:tc><w:tcPr><w:tcW w:w=\"9026\" w:type=\"dxa\"/></w:tcPr>";
        body+=paragraph(std::get<0>(key)+" "+title+(id.starts_with("R-")?"强制准则":"建议准则"),true,false,true);
        // Keep the canonical ASCII identifier together at the start of a line.
        body+=paragraph(id+"："+std::string(detail->summary),true,false,true);
        std::map<std::string,std::size_t> fileNames;
        for(const auto& [file,locations]:group.files){(void)locations;++fileNames[pathText(file.filename())];}
        std::size_t fileNo=0;
        for(const auto& [file,locations]:group.files) {
            body+=paragraph(std::to_string(++fileNo)+". "+(file.empty()?"工程级问题":pathText(fileNames[pathText(file.filename())]>1?file:file.filename())),true,false,true);
            if(file.empty()){body+=paragraph("该问题需要结合工程配置或整体设计复核。");continue;}
            const std::string* snapshot=nullptr;bool conflict=false;
            for(const auto& source:result.sourceSnapshots)if(source.path().lexically_normal()==file){if(snapshot&&*snapshot!=source.content())conflict=true;snapshot=&source.content();}
            if(!snapshot||conflict){for(auto line:locations)body+=paragraph("Line "+std::to_string(line)+"：无法可靠取得分析时的源码快照，请重新分析。",false,true);continue;}
            std::string converted;
            if (!validUtf8(*snapshot)) {
                if (const auto decoded = legacySourceUtf8(*snapshot)) {
                    converted = *decoded;
                    snapshot = &converted;
                }
            }
            std::vector<std::string> lines;std::istringstream stream(*snapshot);for(std::string line;std::getline(stream,line);){if(!line.empty()&&line.back()=='\r')line.pop_back();lines.push_back(std::move(line));}
            for(auto line:locations){
                if(line==0||line>lines.size()){
                    body+=paragraph("Line "+std::to_string(line)+"：超出源码范围。",false,true);
                    continue;
                }
                body+=paragraph("Line "+std::to_string(line)+": "+lines[line-1],false,true);
            }
        }
        body+="</w:tc></w:tr>";
    }
    body+="</w:tbl>";
    if (!result.waivedViolations.empty()) {
        body += paragraph("");
        body += "<w:tbl><w:tblPr><w:tblW w:w=\"9026\" w:type=\"dxa\"/><w:tblBorders>";
        for (auto edge : {"top","left","bottom","right","insideH","insideV"}) {
            body += "<w:" + std::string(edge) + " w:val=\"single\" w:sz=\"6\" w:color=\"000000\"/>";
        }
        body += "</w:tblBorders><w:tblLayout w:type=\"fixed\"/><w:tblCellMar>"
                "<w:top w:w=\"100\" w:type=\"dxa\"/><w:left w:w=\"140\" w:type=\"dxa\"/>"
                "<w:bottom w:w=\"100\" w:type=\"dxa\"/><w:right w:w=\"140\" w:type=\"dxa\"/>"
                "</w:tblCellMar></w:tblPr><w:tblGrid><w:gridCol w:w=\"9026\"/></w:tblGrid>"
                "<w:tr><w:trPr><w:tblHeader/></w:trPr><w:tc><w:tcPr><w:tcW w:w=\"9026\" w:type=\"dxa\"/></w:tcPr>"
                "<w:p><w:pPr><w:jc w:val=\"center\"/></w:pPr><w:r>" + unifiedRunPr() +
                "<w:t>豁免项及审批理由清单</w:t></w:r></w:p></w:tc></w:tr>";
        std::size_t idx = 0;
        for (const auto& w : result.waivedViolations) {
            const auto id = analysis::standardRuleDisplayId(w.violation.ruleId);
            body += "<w:tr><w:tc><w:tcPr><w:tcW w:w=\"9026\" w:type=\"dxa\"/></w:tcPr>";
            body += paragraph(std::to_string(++idx) + ". [" + id + "] " +
                pathText(w.violation.file.filename()) + ":" + std::to_string(w.violation.line), true, false, true);
            if (!w.violation.message.empty()) {
                body += paragraph("原检测问题：" + w.violation.message);
            }
            body += paragraph("豁免理由：" + w.waiver.reason);
            std::string meta = "申请人：" + (w.waiver.author.empty() ? "未填写" : w.waiver.author) +
                               "    审批人：" + (w.waiver.approver.empty() ? "未填写" : w.waiver.approver) +
                               "    审批日期：" + (w.waiver.createdAt.empty() ? "未填写" : w.waiver.createdAt);
            body += paragraph(meta);
            body += "</w:tc></w:tr>";
        }
        body += "</w:tbl>";
    }
    body += "<w:sectPr><w:pgSz w:w=\"11906\" w:h=\"16838\"/><w:pgMar w:top=\"1440\" w:right=\"1440\" w:bottom=\"1440\" w:left=\"1440\" w:header=\"720\" w:footer=\"720\"/></w:sectPr>";
    const std::string declaration="<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>";
    zip(out,{
        {"[Content_Types].xml",declaration+"<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\"><Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/><Default Extension=\"xml\" ContentType=\"application/xml\"/><Override PartName=\"/word/document.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml\"/><Override PartName=\"/word/styles.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.styles+xml\"/></Types>"},
        {"_rels/.rels",declaration+"<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\"><Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"word/document.xml\"/></Relationships>"},
        {"word/document.xml",declaration+"<w:document xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\"><w:body>"+body+"</w:body></w:document>"},
        {"word/_rels/document.xml.rels",declaration+"<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\"><Relationship Id=\"styles\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles\" Target=\"styles.xml\"/></Relationships>"},
        {"word/styles.xml",declaration+"<w:styles xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\"><w:docDefaults><w:rPrDefault><w:rPr><w:rFonts w:ascii=\"Times New Roman\" w:hAnsi=\"Times New Roman\" w:cs=\"Times New Roman\" w:eastAsia=\"宋体\"/><w:sz w:val=\"21\"/><w:szCs w:val=\"21\"/><w:lang w:val=\"zh-CN\"/></w:rPr></w:rPrDefault></w:docDefaults></w:styles>"}
    });
}

namespace {
void appendUtf8CodePoint(std::string& out, std::uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.append("\xEF\xBF\xBD");
    }
}

std::string sanitizeUtf8(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t at = 0; at < raw.size();) {
        const auto next = scalar(raw, at);
        if (next.valid) {
            out.append(raw.substr(at, next.bytes));
        } else {
            out.append("\xEF\xBF\xBD");
        }
        at += next.bytes;
    }
    return out;
}

std::string decodeUtf16ToUtf8(std::string_view raw, bool bigEndian) {
    std::size_t offset = 0;
    if (raw.size() >= 2) {
        const auto b0 = static_cast<unsigned char>(raw[0]);
        const auto b1 = static_cast<unsigned char>(raw[1]);
        if ((bigEndian && b0 == 0xFE && b1 == 0xFF) ||
            (!bigEndian && b0 == 0xFF && b1 == 0xFE)) {
            offset = 2;
        }
    }
    auto readUnit = [&](std::size_t pos) -> std::uint16_t {
        const auto b0 = static_cast<unsigned char>(raw[pos]);
        const auto b1 = static_cast<unsigned char>(raw[pos + 1]);
        return bigEndian ? static_cast<std::uint16_t>((b0 << 8) | b1)
                         : static_cast<std::uint16_t>((b1 << 8) | b0);
    };
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = offset; i + 1 < raw.size(); i += 2) {
        const std::uint16_t u1 = readUnit(i);
        if (u1 >= 0xD800 && u1 <= 0xDBFF && i + 3 < raw.size()) {
            const std::uint16_t u2 = readUnit(i + 2);
            if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                const std::uint32_t cp = 0x10000 +
                    ((static_cast<std::uint32_t>(u1 - 0xD800) << 10) |
                     static_cast<std::uint32_t>(u2 - 0xDC00));
                appendUtf8CodePoint(out, cp);
                i += 2;
                continue;
            }
        }
        if (u1 >= 0xD800 && u1 <= 0xDFFF) {
            out.append("\xEF\xBF\xBD");
        } else {
            appendUtf8CodePoint(out, u1);
        }
    }
    if ((raw.size() - offset) % 2 != 0) {
        out.append("\xEF\xBF\xBD");
    }
    return out;
}

std::string decodeLatin1ToUtf8(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        appendUtf8CodePoint(out, ch);
    }
    return out;
}

std::string decodeGb18030Lenient(std::string_view raw) {
    if (const auto exact = legacySourceUtf8(raw)) return *exact;
#ifdef _WIN32
    if (raw.empty()) return {};
    const int inputLen = static_cast<int>(std::min<std::size_t>(
        raw.size(), static_cast<std::size_t>(std::numeric_limits<int>::max())));
    int wideLen = MultiByteToWideChar(54936, 0, raw.data(), inputLen, nullptr, 0);
    UINT cp = 54936;
    if (wideLen <= 0) {
        cp = 936;
        wideLen = MultiByteToWideChar(cp, 0, raw.data(), inputLen, nullptr, 0);
    }
    if (wideLen > 0) {
        std::wstring wide(static_cast<std::size_t>(wideLen), L'\0');
        MultiByteToWideChar(cp, 0, raw.data(), inputLen, wide.data(), wideLen);
        const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wideLen, nullptr, 0, nullptr, nullptr);
        if (utf8Len > 0) {
            std::string out(static_cast<std::size_t>(utf8Len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, wide.data(), wideLen, out.data(), utf8Len, nullptr, nullptr);
            return out;
        }
    }
#else
    auto converter = iconv_open("UTF-8//IGNORE", "GB18030");
    if (converter != reinterpret_cast<iconv_t>(-1)) {
        std::string result(raw.size() * 4 + 16, '\0');
        char* input = const_cast<char*>(raw.data());
        char* output = result.data();
        auto remainingInput = raw.size(), remainingOutput = result.size();
        iconv(converter, &input, &remainingInput, &output, &remainingOutput);
        iconv_close(converter);
        result.resize(result.size() - remainingOutput);
        return sanitizeUtf8(result);
    }
#endif
    return sanitizeUtf8(raw);
}
} // namespace

std::string decodeSourceWithEncoding(std::string_view raw, std::string_view encodingId) {
    if (encodingId == "utf-8" || encodingId == "utf-8-bom") {
        if (raw.size() >= 3 && raw.compare(0, 3, "\xEF\xBB\xBF") == 0) {
            raw.remove_prefix(3);
        }
        return validUtf8(raw) ? std::string(raw) : sanitizeUtf8(raw);
    }
    if (encodingId == "gb18030" || encodingId == "gbk" || encodingId == "ansi") {
        return decodeGb18030Lenient(raw);
    }
    if (encodingId == "utf-16le") {
        return decodeUtf16ToUtf8(raw, false);
    }
    if (encodingId == "utf-16be") {
        return decodeUtf16ToUtf8(raw, true);
    }
    if (encodingId == "latin1" || encodingId == "iso-8859-1") {
        return decodeLatin1ToUtf8(raw);
    }
    // "auto": BOM check -> UTF-8 -> GB18030/GBK -> sanitized UTF-8
    if (raw.size() >= 3 && raw.compare(0, 3, "\xEF\xBB\xBF") == 0) {
        const auto body = raw.substr(3);
        if (validUtf8(body)) return std::string(body);
    }
    if (raw.size() >= 2) {
        const auto b0 = static_cast<unsigned char>(raw[0]);
        const auto b1 = static_cast<unsigned char>(raw[1]);
        if (b0 == 0xFF && b1 == 0xFE) return decodeUtf16ToUtf8(raw, false);
        if (b0 == 0xFE && b1 == 0xFF) return decodeUtf16ToUtf8(raw, true);
    }
    if (validUtf8(raw)) return std::string(raw);
    if (const auto decoded = legacySourceUtf8(raw)) return *decoded;
    return sanitizeUtf8(raw);
}

std::string decodeSourceToUtf8(std::string_view raw) {
    return decodeSourceWithEncoding(raw, "auto");
}
}
