#include "adapters/aws_crt/multipart_xml.h"

#include <cassert>
#include <stdexcept>
#include <string>

namespace {
using namespace ft::mp;
using std::string;

// 错误消息必须固定，不能带出请求标识、服务端错误描述或原始 XML。
template<class Fn>
void rejected(Fn fn) {
    try {
        fn();
        assert(false && "unexpected success");
    } catch (const std::runtime_error& error) {
        assert(string(error.what()) == "Invalid S3 multipart data");
    }
}

string create(const string& id) {
    return "<InitiateMultipartUploadResult><UploadId>" + id + "</UploadId></InitiateMultipartUploadResult>";
}

string completed(const string& tag) {
    return "<CompleteMultipartUploadResult><ETag>" + tag + "</ETag></CompleteMultipartUploadResult>";
}

void identifiers() {
    const string source = "\xef\xbb\xbf<?xml version='1.0' encoding=\"UTF-8\" standalone='yes'?>\n"
        "<InitiateMultipartUploadResult xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">"
        "<Bucket>sample</Bucket><Key>file</Key><Extra a='1&gt;2'/>"
        "<UploadId>abc+/%=&amp;&lt;&gt;&quot;&apos;&#x4E2D;&#25991;&#x1F600;</UploadId>"
        "</InitiateMultipartUploadResult>";
    const string id = parseUploadId(source);
    assert(id == u8"abc+/%=&<>\"'中文😀");
    assert(encodeUploadId(id) == "abc%2B%2F%25%3D%26%3C%3E%22%27%E4%B8%AD%E6%96%87%F0%9F%98%80");
    assert(encodeUploadId("A9-_.~%2F") == "A9-_.~%252F");
    assert(parseUploadId(create("a&amp;quot;b")) == "a&quot;b");
    assert(parseUploadId(create(string(2048, 'a'))) == string(2048, 'a'));
    for (const string& invalid : {string(), string(2049, 'a'), string("a\0b", 3), string("x\r\n"),
                                  string("\xc0\xaf"), string("\xed\xa0\x80")}) {
        rejected([&] { parseUploadId(create(invalid)); });
        rejected([&] { encodeUploadId(invalid); });
    }
    for (const char* entity : {"&bad;", "&amp", "&#;", "&#x;", "&#0;", "&#xD800;", "&#x110000;",
                               "&#99999999999999999999999;", "&lt &#xA;"}) {
        rejected([&] { parseUploadId(create(entity)); });
    }
}

void completion() {
    const string longest = "\"" + string(253, 'a') + "\"";
    assert(validETag(longest) && parseCompletion(completed(longest)) == longest);
    assert(parseCompletion(completed("&#34;abc-2&#x22;")) == "\"abc-2\"");
    const string tag = "\"a&<>'\"";
    const string escaped = "&quot;a&amp;&lt;&gt;&apos;&quot;";
    assert(parseCompletion(completed(escaped)) == tag);
    for (const char* invalid : {"", "\"\"", "unquoted", "W/\"weak\"", "\"a b\"", "\"x\"y\"",
                                "\"x\ny\"", "\"\t\"", "\"\x7f\"", "\"\xc2\x85\""}) {
        assert(!validETag(invalid));
        rejected([&] { parseCompletion(completed(invalid)); });
    }
    assert(!validETag("\"" + string(254, 'x') + "\""));
    const ft::Receipts parts{{2, {3, "\"z\""}}, {1, {5, tag}}};
    assert(completionBody(parts) == "<CompleteMultipartUpload><Part><PartNumber>1</PartNumber><ETag>" +
           escaped + "</ETag></Part><Part><PartNumber>2</PartNumber><ETag>&quot;z&quot;</ETag></Part>"
           "</CompleteMultipartUpload>");
    rejected([] { completionBody({}); });
    rejected([] { completionBody({{0, {2, "\"x\""}}}); });
    rejected([] { completionBody({{1, {2, "\"x\""}}, {3, {2, "\"z\""}}}); });
    rejected([] { completionBody({{1, {0, "\"x\""}}}); });
    rejected([] { completionBody({{1, {1, "bad"}}}); });
}

void structure() {
    // URL 过期与无权访问都可能返回 403。只能由明确、完整且无歧义的错误触发重签。
    assert(isExpiredUrl("<Error><Code>ExpiredToken</Code></Error>"));
    assert(isExpiredUrl("<Error><Code>RequestExpired</Code></Error>"));
    assert(isExpiredUrl("<Error><Code>ExpiredTokenException</Code></Error>"));
    assert(isExpiredUrl("<Error><Code>AccessDenied</Code><Message>Request has expired.</Message></Error>"));
    assert(!isExpiredUrl("<Error><Code>SignatureDoesNotMatch</Code><Message>Request has expired</Message></Error>"));
    assert(!isExpiredUrl("<Error><Code>AccessDenied</Code><Message>Access Denied</Message></Error>"));
    assert(!isExpiredUrl("<Error><Code>AccessDenied</Code><Other><Message>Request has expired</Message></Other></Error>"));
    assert(!isExpiredUrl("<Error><Code>AccessDenied</Code><Message>Request has expired</Message>"
                         "<Message>denied</Message></Error>"));
    assert(!isExpiredUrl("<Error><Code>RequestExpired</Code></Error>broken"));
    assert(isExpiredToken("<Error><Code>ExpiredToken</Code><Message>expired</Message></Error>"));
    assert(!isExpiredToken("<Error><Code>AccessDenied</Code><Message>ExpiredToken</Message></Error>"));
    assert(!isExpiredToken("<Error><Code>ExpiredToken</Code><Code>AccessDenied</Code></Error>"));
    assert(!isExpiredToken("<Error><Detail><Code>ExpiredToken</Code></Detail></Error>"));
    assert(!isExpiredToken("<Error><Code>ExpiredToken</Code></Error>trailing"));
    assert(parseCompletion(" \r\n<?xml version=\"1.0\"?>\n<!--ok-->"
        "<CompleteMultipartUploadResult xmlns='http://s3.amazonaws.com/doc/2006-03-01/'>"
        "<Location>one&amp;two</Location><ETag>\"ab-2\"</ETag><Extra><Nested/></Extra>"
        "</CompleteMultipartUploadResult>  \n") == "\"ab-2\"");
    for (const char* invalid : {
        "<Error><Message>secret</Message><ETag>\"x\"</ETag></Error>",
        "<Other><ETag>\"x\"</ETag></Other>",
        "<CompleteMultipartUploadResult><ETag>\"x\"</ETag><Error/></CompleteMultipartUploadResult>",
        "<CompleteMultipartUploadResult><Extra><Error/></Extra><ETag>\"x\"</ETag></CompleteMultipartUploadResult>",
        "<CompleteMultipartUploadResult><Extra><ETag>\"x\"</ETag></Extra></CompleteMultipartUploadResult>",
        "<CompleteMultipartUploadResult><ETag>\"x\"</ETag><ETag>\"x\"</ETag></CompleteMultipartUploadResult>",
        "<CompleteMultipartUploadResult><ETag>\"x\"</Wrong></CompleteMultipartUploadResult>",
        "<CompleteMultipartUploadResult><ETag>\"x\"</ETag>",
        "<CompleteMultipartUploadResult a='1' a='1'><ETag>\"x\"</ETag></CompleteMultipartUploadResult>",
        "<CompleteMultipartUploadResult><ETag>\"x\"</ETag></CompleteMultipartUploadResult><Error/>"}) {
        rejected([&] { parseCompletion(invalid); });
    }
    for (const char* prefix : {"<!DOCTYPE x [<!ENTITY m 'secret'>]>", "<?other?>", "<?xml?>",
                               "<?xml version='1.0' encoding='UTF-16'?>", "<!-- unclosed", "<!DOCTYPE x>"}) {
        rejected([&] { parseUploadId(prefix + create("secret")); });
    }
    rejected([] { parseUploadId(create("one</UploadId><UploadId>two")); });
    rejected([] { parseUploadId(create("one<Extra/>two")); });
    rejected([] { parseUploadId(create("bad]]>data")); });
    string deep;
    for (int i = 0; i < 128; ++i) deep += "<Extra>";
    for (int i = 0; i < 128; ++i) deep += "</Extra>";
    rejected([&] { parseUploadId("<InitiateMultipartUploadResult>" + deep +
                                "<UploadId>x</UploadId></InitiateMultipartUploadResult>"); });
    rejected([] { parseUploadId(string(8 * 1024 * 1024, ' ') + create("x")); });
}

string page(const string& text) {
    return "<ListPartsResult xmlns='http://s3.amazonaws.com/doc/2006-03-01/'>" + text + "</ListPartsResult>";
}

string part(string number, string size = "5242880", string tag = "&#34;value&#34;") {
    return "<Part><PartNumber>" + number + "</PartNumber><LastModified>ignored</LastModified><ETag>" +
           tag + "</ETag><Size>" + size + "</Size></Part>";
}

const string done = "<IsTruncated>false</IsTruncated>";
const string more = "<IsTruncated>true</IsTruncated>";

void pages() {
    ft::Receipts receipts;
    assert(parseListPage(page(done), "u&1", 0, 7, receipts) == 0 && receipts.empty());
    const string first = page("<UploadId>u&amp;1</UploadId><PartNumberMarker>0</PartNumberMarker>"
                              "<NextPartNumberMarker>4</NextPartNumberMarker><MaxParts>2</MaxParts>" +
                              more + part("1") + part("4", "4294967297", "&quot;x&amp;y&quot;"));
    const uint32_t marker = parseListPage(first, "u&1", 0, 7, receipts);
    assert(marker == 4 && receipts.size() == 2 && receipts.at(1).length == 5242880);
    assert(receipts.at(4).length == 4294967297ULL && receipts.at(4).etag == "\"x&y\"");
    const string last = page("<PartNumberMarker>4</PartNumberMarker>" + done + part("7", "8"));
    assert(parseListPage(last, "u&1", marker, 7, receipts) == 0);
    assert(receipts.size() == 3 && receipts.at(7).etag == "\"value\"" && receipts.at(7).length == 8);
}

// 每个错误页都带有至少一条合法回执，确保错误时没有部分合入。
void badPage(const string& content) {
    ft::Receipts receipts{{1, {5, "\"original\""}}};
    rejected([&] { parseListPage(page(part("2") + content), "u", 1, 7, receipts); });
    assert(receipts.size() == 1 && receipts.at(1).length == 5 && receipts.at(1).etag == "\"original\"");
}

void parts() {
    for (const char* invalid : {"", "0", "-1", "+3", "3.0", "3x", " 3", "18446744073709551616"}) {
        badPage(done + part(invalid));
        badPage(done + part("3", invalid));
    }
    for (const char* n : {"1", "2", "8", "4294967299"}) badPage(done + part(n));
    badPage(done + part("5") + part("4"));
    badPage(done + part("3", "1", "weak"));
    badPage(done + "<Part><ETag>\"x\"</ETag><PartNumber>3</PartNumber></Part>");
    badPage(done + "<Size>1</Size>");
    badPage(done + "<Other>" + part("3") + "</Other>");
    badPage(done + part("3", "2</Size><Size>2"));
    badPage(done + "<MaxParts>1</MaxParts>" + part("3"));
    ft::Receipts existing{{2, {5, "\"original\""}}};
    rejected([&] { parseListPage(page(done + part("2")), "u", 1, 7, existing); });
    assert(existing.at(2).length == 5);
}

void markers() {
    badPage(done + "<UploadId>wrong</UploadId>");
    badPage(done + "<UploadId>u</UploadId><UploadId>u</UploadId>");
    badPage(done + "<PartNumberMarker>0</PartNumberMarker>");
    badPage("");
    badPage("<IsTruncated>1</IsTruncated>");
    badPage(done + more);
    badPage(more);
    for (const string marker : {"0", "1", "3", "8", "-1", "2x", "4294967298"}) {
        badPage(more + "<NextPartNumberMarker>" + marker + "</NextPartNumberMarker>");
    }
    badPage(done + "<NextPartNumberMarker>7</NextPartNumberMarker>");
    ft::Receipts receipts;
    rejected([&] { parseListPage(page(more + "<NextPartNumberMarker>2</NextPartNumberMarker>"),
                                  "u", 1, 7, receipts); });
    assert(receipts.empty());
}
} // namespace

int main(int argc, char** argv) {
    assert(argc == 2);
    const string action = argv[1];
    if (action == "id") identifiers();
    else if (action == "completion") completion();
    else if (action == "xml") structure();
    else if (action == "pages") pages();
    else if (action == "parts") parts();
    else if (action == "markers") markers();
    else return 1;
}
