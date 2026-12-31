#include "multipart_xml.h"

#include <charconv>
#include <map>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace ft::mp {
namespace {
using View = std::string_view;
using Fields = std::map<View, std::string>;
constexpr View createRoot = "InitiateMultipartUploadResult";
constexpr View completeRoot = "CompleteMultipartUploadResult";
constexpr View listRoot = "ListPartsResult";
constexpr View spaces = " \t\r\n";

void require(bool ok) {
    if (!ok) throw std::runtime_error("Invalid S3 multipart data");
}

bool alpha(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool digit(unsigned char c) { return c >= '0' && c <= '9'; }

// XML 只接受 UTF-8。标识符还需排除空白控制符，避免换行等字节进入请求头。
bool validText(View text, bool xml = false) {
    for (size_t i = 0; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (xml && spaces.find(text[i]) != View::npos) continue;
        if (c < 0x20 || c == 0x7f) return false;
        if (c < 0x80) continue;
        if (c < 0xc2 || c > 0xf4) return false;
        const unsigned n = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (text.size() - i <= n) return false;
        uint32_t cp = c & (0x3f >> n);
        for (unsigned j = 0; j < n; ++j) {
            const auto b = static_cast<unsigned char>(text[++i]);
            if ((b & 0xc0) != 0x80) return false;
            cp = (cp << 6) | (b & 0x3f);
        }
        if (cp < 0xa0 || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) ||
            (cp >= 0xd800 && cp <= 0xdfff) || cp == 0xfffe || cp == 0xffff || cp > 0x10ffff) return false;
    }
    return true;
}

void checkId(View id) {
    require(!id.empty() && id.size() <= 2048 && id.find_first_not_of(' ') != View::npos && validText(id));
}

uint64_t number(View text, int base = 10) {
    uint64_t value = 0;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value, base);
    require(parsed.ec == std::errc{} && parsed.ptr == end);
    return value;
}

void appendReference(std::string& out, View ref) {
    if (ref == "amp") out += '&';
    else if (ref == "quot") out += '"';
    else if (ref == "apos") out += '\'';
    else if (ref == "lt") out += '<';
    else if (ref == "gt") out += '>';
    else {
        require(ref.size() > 1 && ref.front() == '#');
        const bool hex = ref[1] == 'x';
        const auto cp = number(ref.substr(hex ? 2 : 1), hex ? 16 : 10);
        require(cp <= 0x10ffff);
        if (cp < 0x80) out += static_cast<char>(cp);
        else {
            unsigned n = cp < 0x800 ? 1 : cp < 0x10000 ? 2 : 3;
            out += static_cast<char>((0xff << (7 - n)) | (cp >> (6 * n)));
            while (n) out += static_cast<char>(0x80 | ((cp >> (6 * --n)) & 0x3f));
        }
    }
}

// 仅展开预定义实体和数字字符引用，按原输入单次扫描，禁止递归替换。
std::string decode(View raw) {
    std::string out;
    while (!raw.empty()) {
        const auto at = raw.find('&');
        out += raw.substr(0, at);
        if (at == View::npos) break;
        const auto end = raw.find(';', at + 1);
        require(end != View::npos);
        appendReference(out, raw.substr(at + 1, end - at - 1));
        raw.remove_prefix(end + 1);
    }
    require(validText(out, true));
    return out;
}

const std::string& field(const Fields& fields, View name) {
    const auto it = fields.find(name);
    require(it != fields.end());
    return it->second;
}

// 只保存协议所需的直属字段。扩展元素可以忽略，但其中不得藏入同名字段或错误节点。
bool scalar(View parent, View name) {
    if (name == "Code") require(parent == "Error");
    else if (name == "Message" && parent == "Error") return true;
    else if (name == "UploadId") require(parent == createRoot || parent == listRoot);
    else if (name == "ETag") require(parent == completeRoot || parent == "Part");
    else if (name == "Size" || name == "PartNumber") require(parent == "Part");
    else if (name == "IsTruncated" || name == "NextPartNumberMarker" ||
             name == "PartNumberMarker" || name == "MaxParts") require(parent == listRoot);
    else return false;
    return true;
}

// S3 响应所需的受限 XML 子集。按层检查闭合标签，不加载 DTD 或外部资源。
class Document {
    View rest;
    size_t nodes = 0;

    bool take(View literal) {
        if (rest.substr(0, literal.size()) != literal) return false;
        rest.remove_prefix(literal.size());
        return true;
    }

    bool skip() {
        const auto n = rest.find_first_not_of(spaces);
        rest.remove_prefix(std::min(n, rest.size()));
        return n != 0;
    }

    View name(bool attribute = false) {
        require(!rest.empty() && (alpha(rest.front()) || rest.front() == '_'));
        size_t n = 1;
        for (; n < rest.size(); ++n) {
            const auto c = rest[n];
            if (!alpha(c) && !digit(c) && c != '-' && c != '_' && c != '.' && !(attribute && c == ':')) break;
        }
        require(n <= 128);
        const auto result = rest.substr(0, n);
        rest.remove_prefix(n);
        return result;
    }

    Fields attributes() {
        Fields fields;
        while (skip() && !rest.empty() && (alpha(rest.front()) || rest.front() == '_')) {
            auto key = name(true);
            skip();
            require(take("="));
            skip();
            require(!rest.empty() && (rest.front() == '"' || rest.front() == '\''));
            const auto end = rest.find(rest.front(), 1);
            require(end != View::npos);
            const auto raw = rest.substr(1, end - 1);
            require(raw.find('<') == View::npos && fields.size() < 32 && fields.emplace(key, decode(raw)).second);
            rest.remove_prefix(end + 1);
        }
        return fields;
    }

    bool comment() {
        if (!take("<!--")) return false;
        auto end = rest.find("--");
        require(end != View::npos);
        rest.remove_prefix(end);
        require(take("-->"));
        return true;
    }

    void element(View parent, unsigned depth) {
        require(depth <= 24 && ++nodes <= 32768 && take("<"));
        auto key = name();
        require(key != "Error" || (!depth && parent == "Error"));
        if (!depth) require(key == parent);
        else require(key != createRoot && key != completeRoot && key != listRoot);
        const bool leaf = scalar(parent, key);
        if (key == "Part") {
            require(parent == listRoot && parts.size() < 1000);
            parts.emplace_back();
        }
        const auto attrs = attributes();
        if (attrs.count("xmlns")) require(depth == 0);
        std::string value;
        if (!take("/>")) {
            require(take(">"));
            while (!take("</")) {
                if (comment()) continue;
                const auto end = rest.find('<');
                require(end != View::npos);
                if (end == 0) {
                    require(!leaf);
                    element(key, depth + 1);
                } else {
                    auto raw = rest.substr(0, end);
                    require(raw.find("]]>") == View::npos);
                    auto text = decode(raw);
                    if (leaf) value += text;
                    else if (!depth || key == "Part") require(text.find_first_not_of(spaces) == View::npos);
                    rest.remove_prefix(end);
                }
            }
            require(name() == key);
            skip();
            require(take(">"));
        }
        if (leaf) {
            auto& dest = parent == "Part" ? parts.back() : fields;
            require(dest.emplace(key, std::move(value)).second);
        }
    }

public:
    Fields fields;
    std::vector<Fields> parts;

    Document(View body, View root) : rest(body) {
        require(body.size() <= 8 * 1024 * 1024 && validText(body, true));
        take("\xef\xbb\xbf");
        skip();
        if (take("<?xml")) {
            const auto attrs = attributes();
            require(field(attrs, "version") == "1.0" && take("?>"));
            for (const auto& [key, value] : attrs) {
                if (key == "encoding") require(value == "UTF-8" || value == "utf-8");
                else if (key == "standalone") require(value == "yes" || value == "no");
                else require(key == "version");
            }
        }
        do { skip(); } while (comment());
        element(root, 0);
        do { skip(); } while (comment());
        require(rest.empty());
    }
};
} // namespace

bool isExpiredToken(const std::string& body) noexcept {
    try {
        const Document error(body, "Error");
        return field(error.fields, "Code") == "ExpiredToken";
    } catch (...) {
        return false;
    }
}

bool isExpiredUrl(const std::string& body) noexcept {
    try {
        const Document error(body, "Error");
        const auto& code = field(error.fields, "Code");
        if (code == "ExpiredToken" || code == "RequestExpired" || code == "ExpiredTokenException") return true;
        if (code != "AccessDenied") return false;
        const auto& message = field(error.fields, "Message");
        return message == "Request has expired" || message == "Request has expired.";
    } catch (...) { return false; }
}

bool validETag(const std::string& tag) {
    return tag.size() >= 3 && tag.size() <= 255 && tag.front() == '"' && tag.back() == '"' &&
           tag.find('"', 1) == tag.size() - 1 && tag.find(' ') == std::string::npos && validText(tag);
}

std::string parseUploadId(const std::string& body) {
    const Document doc(body, createRoot);
    const auto& id = field(doc.fields, "UploadId");
    checkId(id);
    return id;
}

std::string parseCompletion(const std::string& body) {
    const Document doc(body, completeRoot);
    const auto& tag = field(doc.fields, "ETag");
    require(validETag(tag));
    return tag;
}

uint32_t parseListPage(const std::string& body, const std::string& uploadId, uint32_t previous,
                       uint32_t maxPart, ft::Receipts& output) {
    checkId(uploadId);
    require(maxPart && previous <= maxPart);
    const Document doc(body, listRoot);
    const auto& fields = doc.fields;
    if (fields.count("UploadId")) require(field(fields, "UploadId") == uploadId);
    if (fields.count("PartNumberMarker")) require(number(field(fields, "PartNumberMarker")) == previous);
    if (fields.count("MaxParts")) {
        const auto limit = number(field(fields, "MaxParts"));
        require(limit <= 1000 && doc.parts.size() <= limit);
    }
    const auto& more = field(fields, "IsTruncated");
    require(more == "true" || more == "false");
    ft::Receipts page;
    auto last = previous;
    for (const auto& part : doc.parts) {
        const auto n = number(field(part, "PartNumber"));
        const auto size = number(field(part, "Size"));
        const auto& tag = field(part, "ETag");
        require(n > last && n <= maxPart && size > 0 && validETag(tag));
        last = static_cast<uint32_t>(n);
        require(!output.count(last));
        page.emplace(last, ft::Receipt{size, tag});
    }
    const auto next = fields.count("NextPartNumberMarker") ? number(field(fields, "NextPartNumberMarker")) : 0;
    if (more == "true") require(last > previous && next == last);
    else require(next == 0 || next == last);
    // 先校验整页和游标，再一次合入。错误页不能留下部分回执。
    output.merge(page);
    return more == "true" ? last : 0;
}

std::string completionBody(const ft::Receipts& ordered) {
    require(!ordered.empty() && ordered.size() <= 10000);
    std::string xml = "<CompleteMultipartUpload>";
    uint32_t expected = 1;
    for (const auto& [n, part] : ordered) {
        require(n == expected++ && part.length && validETag(part.etag));
        xml += "<Part><PartNumber>" + std::to_string(n) + "</PartNumber><ETag>";
        for (char c : part.etag) {
            switch (c) {
                case '"': xml += "&quot;"; break;
                case '\'': xml += "&apos;"; break;
                case '&': xml += "&amp;"; break;
                case '<': xml += "&lt;"; break;
                case '>': xml += "&gt;"; break;
                default: xml += c;
            }
        }
        xml += "</ETag></Part>";
    }
    return xml + "</CompleteMultipartUpload>";
}

std::string encodeUploadId(const std::string& id) {
    checkId(id);
    constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : id) {
        if (alpha(c) || digit(c) || c == '-' || c == '_' || c == '.' || c == '~') out += c;
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}
} // namespace ft::mp
