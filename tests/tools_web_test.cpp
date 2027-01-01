// tools-web: URL policy (SSRF guard), HTML->text extraction, and the two
// tools (web_fetch, web_search). The tool tests run against a real loopback
// HTTP server (support/loopback_http_server.hpp) -- exactly the layer a fake
// would paper over.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "minimal/common/units.hpp"
#include "minimal/config/secrets.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/plugins/plugin_loader.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "fetch_tool.hpp"
#include "host_permission_model.hpp"
#include "html_text.hpp"
#include "log_capture.hpp"
#include "loopback_http_server.hpp"
#include "minimal/testing/env_guard.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "search_tool.hpp"
#include "url_policy.hpp"
#include "web_settings.hpp"

using namespace minimal;
using namespace minimal::tools_web;

namespace {

using LoopbackServer = minimal::test::LoopbackHttpServer;
using minimal::test::HttpResponseOf;

tools::ToolContext Context() {
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = std::filesystem::temp_directory_path();
    return ctx;
}

// LoopbackServer only ever binds 127.0.0.1, which url_policy refuses by
// default (that refusal is exactly what the dedicated "loopback URL is
// refused" test below checks) -- every OTHER fetch test exercises the
// transport/parsing behavior against that same loopback server, so it opts
// back in explicitly.
WebSettings LocalSettings() {
    WebSettings settings;
    settings.fetch_allow_private_hosts = true;
    return settings;
}

}  // namespace

// ---------------------------------------------------------------------------
// url_policy
// ---------------------------------------------------------------------------

TEST_CASE("CheckUrl: only http/https schemes are accepted", "[tools_web][url_policy]") {
    CHECK_FALSE(CheckUrl("ftp://example.com/", true).ok);
    CHECK_FALSE(CheckUrl("file:///etc/passwd", true).ok);
    CHECK(CheckUrl("http://93.184.216.34/", true).ok);
}

TEST_CASE("CheckUrl: loopback and private literal addresses are refused by default",
         "[tools_web][url_policy]") {
    const minimal::testing::ProxyEnv direct;
    CHECK_FALSE(CheckUrl("http://127.0.0.1/", false).ok);
    CHECK_FALSE(CheckUrl("http://localhost/", false).ok);
    CHECK_FALSE(CheckUrl("http://10.0.0.5/", false).ok);
    CHECK_FALSE(CheckUrl("http://192.168.1.1/", false).ok);
    CHECK_FALSE(CheckUrl("http://172.16.0.1/", false).ok);
    // The single most common real-world SSRF target: cloud instance metadata.
    CHECK_FALSE(CheckUrl("http://169.254.169.254/", false).ok);
    CHECK_FALSE(CheckUrl("http://[::1]/", false).ok);
    // CGNAT (RFC 6598) and the IETF protocol-assignment block (RFC 7335).
    CHECK_FALSE(CheckUrl("http://100.64.0.1/", false).ok);
    CHECK_FALSE(CheckUrl("http://100.127.255.254/", false).ok);
    CHECK_FALSE(CheckUrl("http://192.0.0.9/", false).ok);
    // Just outside 100.64.0.0/10: still a public unicast address.
    CHECK(CheckUrl("http://100.128.0.1/", true).ok);
}

TEST_CASE("CheckUrl: newly-added special-purpose ranges are refused by default",
         "[tools_web][url_policy]") {
    CHECK_FALSE(CheckUrl("http://198.18.0.1/", false).ok);   // RFC 2544 benchmarking
    CHECK_FALSE(CheckUrl("http://198.19.255.254/", false).ok);
    CHECK_FALSE(CheckUrl("http://224.0.0.1/", false).ok);    // multicast
    CHECK_FALSE(CheckUrl("http://240.0.0.1/", false).ok);    // reserved
    CHECK_FALSE(CheckUrl("http://255.255.255.255/", false).ok);
    CHECK_FALSE(CheckUrl("http://[ff02::1]/", false).ok);    // IPv6 multicast
    CHECK_FALSE(CheckUrl("http://[2002:c000:0204::1]/", false).ok);  // 6to4 (embeds 192.0.2.4)
    // The other IPv4-embedding forms: local-use NAT64, IPv4-compatible,
    // IPv4-translated, Teredo.
    CHECK_FALSE(CheckUrl("http://[64:ff9b:1::a9fe:a9fe]/", false).ok);
    CHECK_FALSE(CheckUrl("http://[::127.0.0.1]/", false).ok);
    CHECK_FALSE(CheckUrl("http://[::ffff:0:a9fe:a9fe]/", false).ok);
    CHECK_FALSE(CheckUrl("http://[2001:0:4136:e378:8000:63bf:3fff:fdd2]/", false).ok);
    // Just outside 198.18.0.0/15: a real public address.
    CHECK(CheckUrl("http://198.20.0.1/", true).ok);
}

TEST_CASE("a host's trailing dot is the same host, and Unicode is refused either way",
          "[tools_web][url_policy]") {
    const minimal::testing::ProxyEnv direct;
    // Regression: `denied.example.` matched no rule for `denied.example`,
    // and with private hosts allowed a Unicode host skipped the ASCII rule.
    CHECK(HostOf("https://api.example.com./x") == "api.example.com");
    CHECK(HostOf("https://[::1]/") == "::1");
    CHECK(OriginOf("https://Example.COM.:8443/") == "https://example.com:8443");
    CHECK_FALSE(CheckUrl("http://b\xc3\xbc" "cher.example/", true).ok);
    // Pinned under both spellings: the transfer uses the URL as written.
    const auto dotted = CheckUrl("https://93.184.216.34./", false);
    REQUIRE(dotted.ok);
    CHECK(dotted.resolve_entries ==
          std::vector<std::string>{"93.184.216.34.:443:93.184.216.34", "93.184.216.34:443:93.184.216.34"});
    // Two dots name no host.
    CHECK_FALSE(CheckUrl("https://example.com../", true).ok);
}

TEST_CASE("CheckUrl: an '@' inside the query or fragment does not rename the host",
         "[tools_web][url_policy]") {
    // Regression: the userinfo-stripping search looked only for '/' as the
    // end of the authority, so an '@' placed in the query or fragment was
    // read as "user@host", vetting the string AFTER it (a public-looking
    // name) while libcurl -- which ends the authority at '/', '?' or '#' --
    // connects to the loopback/metadata address before it. Both must now
    // name the same (refused) host.
    const auto query = CheckUrl("http://127.0.0.1:8080?@example.com/", false);
    CHECK_FALSE(query.ok);
    const auto fragment = CheckUrl("http://169.254.169.254/latest/meta-data#@example.com/", false);
    CHECK_FALSE(fragment.ok);
    // A real userinfo before the authority ends is still stripped correctly.
    const auto real_userinfo = CheckUrl("https://user:pass@93.184.216.34/", false);
    CHECK(real_userinfo.ok);
    CHECK(real_userinfo.host == "93.184.216.34");
}

TEST_CASE("CheckUrl: two '@' in the authority name no host", "[tools_web][url_policy]") {
    // Regression: userinfo was stripped to the FIRST '@', vetting the host
    // "b@127.0.0.1" (unresolvable, so passed through on the proxy path) while
    // a parser splitting at the last '@' connects to 127.0.0.1.
    CHECK_FALSE(CheckUrl("http://a@b@127.0.0.1/", true).ok);
    CHECK_FALSE(HostOf("http://a@b@evil.example/").has_value());
    CHECK_FALSE(OriginOf("https://a@b@evil.example/").has_value());
    // One '@' in the authority, another past it, is still one userinfo.
    CHECK(HostOf("http://user@example.com/x@y") == "example.com");
}

TEST_CASE("CheckUrl: a public literal address is allowed by default",
         "[tools_web][url_policy]") {
    // A literal IP needs no DNS resolution (getaddrinfo parses it directly),
    // so this is hermetic -- no network access happens in this test.
    const auto check = CheckUrl("https://93.184.216.34/", false);
    CHECK(check.ok);
    CHECK(check.host == "93.184.216.34");
}

TEST_CASE("CheckUrl: allow_private_hosts opts out of resolution entirely",
         "[tools_web][url_policy]") {
    CHECK(CheckUrl("http://127.0.0.1/", true).ok);
    CHECK(CheckUrl("http://169.254.169.254/", true).ok);
}

TEST_CASE("CheckUrl: an unparseable URL is refused with a reason", "[tools_web][url_policy]") {
    const auto check = CheckUrl("not-a-url-at-all", false);
    CHECK_FALSE(check.ok);
    CHECK_FALSE(check.reason.empty());
}

TEST_CASE("CheckUrl: a public literal address is allowed WITH a pin entry",
         "[tools_web][url_policy]") {
    // The companion to the malformed-port case below: the normal path must
    // still produce a non-empty resolve_entries, or the fail-closed check
    // there would also reject every legitimate request.
    const minimal::testing::ProxyEnv direct;
    const auto check = CheckUrl("https://93.184.216.34/", false);
    REQUIRE(check.ok);
    CHECK_FALSE(check.resolve_entries.empty());
}

TEST_CASE("CheckUrl: a malformed port is refused, not allowed unpinned",
         "[tools_web][url_policy]") {
    // A garbage port cannot be turned into a CURLOPT_RESOLVE pin entry.
    // This used to fall back to an unpinned ok=true (reasoning: "libcurl
    // will reject the URL itself"), which left the DNS-rebinding window the
    // pin exists to close wide open for however long the connection attempt
    // took to fail.
    const minimal::testing::ProxyEnv direct;
    const auto check = CheckUrl("https://93.184.216.34:notaport/", false);
    CHECK_FALSE(check.ok);
    CHECK(check.resolve_entries.empty());
    CHECK_FALSE(check.reason.empty());
}

TEST_CASE("CheckUrl: a non-ASCII host is refused, never fetched unpinned",
         "[tools_web][url_policy]") {
    // libcurl looks an IDN host up by its punycode form, so a pin keyed by
    // the UTF-8 spelling would never be consulted. Hermetic: refused before
    // any resolution.
    const auto check = CheckUrl("https://b\xC3\xBC" "cher.example/", false);
    CHECK_FALSE(check.ok);
    CHECK(check.resolve_entries.empty());
    CHECK(check.reason.find("xn--") != std::string::npos);
}

TEST_CASE("CheckUrl: through an environment proxy a name passes unresolved, an address is judged",
          "[tools_web][url_policy][proxy]") {
    // The proxy resolves the name, so nothing here can see the address: a
    // name is neither resolved (it need not resolve locally at all) nor
    // pinned. A host written as an address is still refused.
    const minimal::testing::ProxyEnv clean;
    const minimal::testing::ScopedEnv proxy("http_proxy", "http://127.0.0.1:1");
    const auto name = CheckUrl("http://far.invalid/page", false);
    CHECK(name.ok);
    CHECK(name.proxy == "http://127.0.0.1:1");
    CHECK(name.resolve_entries.empty());
    CHECK_FALSE(CheckUrl("http://127.0.0.1/", false).ok);
    CHECK_FALSE(CheckUrl("http://[::1]/", false).ok);
    CHECK_FALSE(CheckUrl("http://169.254.169.254/", false).ok);
    // Every numeric spelling of an address is one, not a name.
    CHECK_FALSE(CheckUrl("http://2130706433/", false).ok);
    CHECK_FALSE(CheckUrl("http://0x7f000001/", false).ok);
    CHECK_FALSE(CheckUrl("http://127.1/", false).ok);
    const auto literal = CheckUrl("http://93.184.216.34/", false);
    CHECK(literal.ok);
    CHECK(literal.resolve_entries.empty());
    // An https URL with only http_proxy set goes direct: resolved and pinned.
    const auto direct = CheckUrl("https://93.184.216.34/", false);
    CHECK(direct.proxy.empty());
    CHECK_FALSE(direct.resolve_entries.empty());
}

TEST_CASE("CheckUrl: a host no_proxy names goes direct, resolved and pinned",
          "[tools_web][url_policy][proxy]") {
    const minimal::testing::ProxyEnv clean;
    const minimal::testing::ScopedEnv proxy("http_proxy", "http://127.0.0.1:1");
    const minimal::testing::ScopedEnv no_proxy("no_proxy", "localhost,93.184.216.0/24");
    // Direct, so resolved here (from the hosts file) and refused as loopback.
    const auto name = CheckUrl("http://localhost/", false);
    CHECK_FALSE(name.ok);
    CHECK(name.proxy.empty());
    const auto literal = CheckUrl("http://93.184.216.34/", false);
    REQUIRE(literal.ok);
    CHECK(literal.proxy.empty());
    CHECK_FALSE(literal.resolve_entries.empty());
}

// ---------------------------------------------------------------------------
// html_text
// ---------------------------------------------------------------------------

TEST_CASE("HtmlToText: strips tags and decodes common entities", "[tools_web][html_text]") {
    const auto text = HtmlToText("<p>Tom &amp; Jerry say &quot;hi&quot;</p>");
    CHECK(text.find("Tom & Jerry say \"hi\"") != std::string::npos);
    CHECK(text.find('<') == std::string::npos);
}

TEST_CASE("HtmlToText: script and style content is dropped wholesale",
         "[tools_web][html_text]") {
    const auto text = HtmlToText(
        "<html><head><style>body{color:red}</style></head>"
        "<body><script>alert('x')</script><p>real content</p></body></html>");
    CHECK(text.find("real content") != std::string::npos);
    CHECK(text.find("color") == std::string::npos);
    CHECK(text.find("alert") == std::string::npos);
}

TEST_CASE("HtmlToText: block elements become line breaks", "[tools_web][html_text]") {
    const auto text = HtmlToText("<p>one</p><p>two</p>");
    const auto first_line_end = text.find('\n');
    REQUIRE(first_line_end != std::string::npos);
    CHECK(text.substr(0, first_line_end).find("one") != std::string::npos);
    CHECK(text.find("two") > first_line_end);
}

TEST_CASE("HtmlToText: numeric entities decode to UTF-8", "[tools_web][html_text]") {
    const auto text = HtmlToText("caf&#233; and &#x2014;dash");   // e-acute, em dash
    CHECK(text.find("caf\xC3\xA9") != std::string::npos);
    CHECK(text.find("\xE2\x80\x94""dash") != std::string::npos);
}

TEST_CASE("HtmlToText: a body of bare '&' with no ';' anywhere does not scan the whole "
         "document per '&'",
         "[tools_web][html_text][invariant]") {
    // DecodeEntity's ';' search used to be unbounded (`html.find(';', pos +
    // 1)` over the FULL string), with only the RESULT compared against the
    // 13-byte entity window afterward -- so a body of mostly '&' with no ';'
    // anywhere scanned from each '&' to end-of-document, O(N^2). Measured on
    // the unfixed code: ~0.1s for 100k '&', ~1.1s for 400k, extrapolating to
    // minutes at real page sizes. Bounded to a comfortably-generous ceiling
    // that the fixed O(N) behavior clears trivially but the old O(N^2)
    // behavior does not (800k chars extrapolates to several seconds under
    // the bug).
    const std::string body(800000, '&');
    const auto start = std::chrono::steady_clock::now();
    const auto text = HtmlToText(body);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(text.size() == body.size());  // every '&' survives as a literal
    CHECK(elapsed < std::chrono::seconds(2));
}

TEST_CASE("HtmlToText: surrogates, NUL, and control entities are dropped, not emitted",
          "[tools_web][html_text][invariant]") {
    // A surrogate codepoint encoded as 3 raw bytes is INVALID UTF-8 (it
    // corrupts every downstream consumer); &#0; emitted a literal NUL, which
    // truncates C-string handling; other C0 controls have no business in the
    // model's text. All dropped.
    const auto surrogate = HtmlToText("&#xD800;after");
    CHECK(surrogate.find("after") != std::string::npos);
    CHECK(surrogate.find("\xED\xA0\x80") == std::string::npos);

    const auto nul = HtmlToText("before&#0;after");
    CHECK(nul.find("before") != std::string::npos);
    CHECK(nul.find("after") != std::string::npos);
    CHECK(nul.find('\0') == std::string::npos);

    const auto esc = HtmlToText("&#27;[31mred");
    CHECK(esc.find("[31mred") != std::string::npos);
    CHECK(esc.find('\x1B') == std::string::npos);
}

TEST_CASE("HtmlToText: malformed markup does not hang or crash", "[tools_web][html_text]") {
    CHECK_NOTHROW(HtmlToText("<div><p>unterminated"));
    CHECK_NOTHROW(HtmlToText("<script>never closed"));
}

TEST_CASE("HtmlToText: a stray '<' is a literal, not the start of eaten markup",
          "[tools_web][html_text]") {
    // Regression: ANY '<' was assumed to start a tag and everything up to
    // the next unrelated '>' was silently eaten -- "if x < 5 then y > 3
    // done" lost "< 5 then y >" entirely, becoming "if x 3 done".
    const auto text = HtmlToText("if x < 5 then y > 3 done");
    CHECK(text.find("x < 5") != std::string::npos);
    CHECK(text.find("y > 3") != std::string::npos);
}

TEST_CASE("HtmlToText: a comment ends at '-->', not at the first '>' inside it",
          "[tools_web][html_text]") {
    // Regression: a comment containing a literal '>' ("<!-- note > hidden
    // -->") had its "tag" end at that inner '>', leaking the comment's tail
    // ("hidden -->") into the output as ordinary text.
    const auto text = HtmlToText("before<!-- note > hidden -->visible");
    CHECK(text.find("before") != std::string::npos);
    CHECK(text.find("visible") != std::string::npos);
    CHECK(text.find("hidden") == std::string::npos);
    CHECK(text.find("note") == std::string::npos);
}

TEST_CASE("HtmlToText: a '>' inside a quoted attribute does not end the tag",
          "[tools_web][html_text]") {
    // Regression: `<a title="a>b">` ended the "tag" at the '>' inside the
    // quoted value, leaking `b">` into the output.
    const auto text = HtmlToText("<a title=\"a>b\">link text</a>");
    CHECK(text.find("link text") != std::string::npos);
    CHECK(text.find("b\">") == std::string::npos);
}

TEST_CASE("HtmlToText: a paragraph gap keeps its one blank line",
          "[tools_web][html_text]") {
    // Regression: pending_newlines could only ever reach 1 (gating the
    // increment on line_has_content, which the SAME newline event flips
    // false before a second consecutive one is counted), so the min(...,2)
    // cap was dead and every paragraph boundary collapsed to a single "\n"
    // instead of the documented "runs of blank lines to at most one".
    const auto text = HtmlToText("<p>a</p><p>b</p>");
    CHECK(text.find("a\n\nb") != std::string::npos);
}

TEST_CASE("HtmlToText: a malformed numeric entity stays literal, not silently decoded",
          "[tools_web][html_text]") {
    // Regression: stoul with a null `pos` out-param doesn't throw on a
    // PARTIAL parse ("12abc" -> 12, silently swallowing "abc"), and an
    // unchecked static_cast<uint32_t> wrapped an out-of-range value
    // ("x100000041" = 4294967361) to 'A' instead of rejecting it.
    const auto partial = HtmlToText("&#12abc;done");
    CHECK(partial.find("abc") != std::string::npos);  // not swallowed into the entity
    CHECK(partial.find("done") != std::string::npos);

    const auto overflow = HtmlToText("&#x100000041;done");
    CHECK(overflow.find('A') == std::string::npos);  // not silently wrapped
    CHECK(overflow.find("done") != std::string::npos);
}

TEST_CASE("HtmlToText: a flood of '&' stays literal and does not decode a garbage tail",
          "[tools_web][html_text]") {
    // The ';' search used to run unbounded from every '&': a page of '&'s was
    // O(N^2). Each '&' must still be emitted literally, and a long garbage
    // tail after one '&' must not be swallowed into an entity.
    const std::string flood(100000, '&');
    CHECK(HtmlToText(flood) == flood);

    const std::string tail = "&" + std::string(64, 'x');
    CHECK(HtmlToText(tail) == tail);

    // The window boundary holds: a body longer than the 13-byte entity window
    // is not an entity even when it eventually finds a ';'.
    const std::string over_window = "&" + std::string(12, 'a') + ";";
    CHECK(HtmlToText(over_window) == over_window);
    CHECK(HtmlToText("&amp;") == "&");
}

// ---------------------------------------------------------------------------
// web_fetch
// ---------------------------------------------------------------------------

TEST_CASE("web_fetch: plain text response is returned as-is", "[tools_web][fetch]") {
    LoopbackServer server({HttpResponseOf(200, "OK", "text/plain", "hello world")});
    auto tool = MakeWebFetchTool(LocalSettings(), net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", server.url()}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "hello world");
}

TEST_CASE("web_fetch: an HTML response is converted to text", "[tools_web][fetch]") {
    LoopbackServer server({HttpResponseOf(200, "OK", "text/html", "<p>hello <b>world</b></p>")});
    auto tool = MakeWebFetchTool(LocalSettings(), net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", server.url()}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("hello world") != std::string::npos);
    CHECK(result.content_text.find('<') == std::string::npos);
}

TEST_CASE("web_fetch: a media type is matched whatever its case", "[tools_web][fetch]") {
    LoopbackServer server({HttpResponseOf(200, "OK", "Text/HTML", "<p>hello <b>world</b></p>"),
                           HttpResponseOf(200, "OK", "IMAGE/PNG", "binary")});
    auto tool = MakeWebFetchTool(LocalSettings(), net::HttpClient{});
    auto ctx = Context();
    const auto html = tool->execute({{"url", server.url()}}, ctx);
    CHECK(html.content_text.find('<') == std::string::npos);
    const auto image = tool->execute({{"url", server.url()}}, ctx);
    CHECK(image.is_error);
}

TEST_CASE("web_fetch: a non-2xx status is a tool error", "[tools_web][fetch]") {
    LoopbackServer server({HttpResponseOf(404, "Not Found", "text/plain", "gone")});
    auto tool = MakeWebFetchTool(LocalSettings(), net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", server.url()}}, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text.find("404") != std::string::npos);
}

TEST_CASE("web_fetch: an absolute redirect is followed", "[tools_web][fetch]") {
    LoopbackServer target({HttpResponseOf(200, "OK", "text/plain", "final")});
    const std::string target_url = target.url();
    LoopbackServer redirector(
        {HttpResponseOf(302, "Found", "text/plain", "", {"Location: " + target_url})});

    auto tool = MakeWebFetchTool(LocalSettings(), net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", redirector.url()}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "final");
}

TEST_CASE("web_fetch: a redirect's scheme is matched case-insensitively", "[tools_web][fetch]") {
    // Regression: `Location: HTTP://...` was reported as no absolute Location.
    LoopbackServer target({HttpResponseOf(200, "OK", "text/plain", "final")});
    std::string target_url = target.url();
    REQUIRE(target_url.starts_with("http://"));
    target_url.replace(0, 4, "HTTP");
    LoopbackServer redirector(
        {HttpResponseOf(302, "Found", "text/plain", "", {"Location: " + target_url})});

    auto tool = MakeWebFetchTool(LocalSettings(), net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", redirector.url()}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "final");
}

TEST_CASE("web_fetch: timeout_ms bounds the whole redirect chain, not each hop",
          "[tools_web][fetch]") {
    // Each hop alone fits the timeout; the two together do not.
    using namespace std::chrono_literals;
    LoopbackServer target({HttpResponseOf(200, "OK", "text/plain", "final")}, 400ms);
    const std::string target_url = target.url();
    LoopbackServer redirector(
        {HttpResponseOf(302, "Found", "text/plain", "", {"Location: " + target_url})}, 400ms);

    auto settings = LocalSettings();
    settings.fetch_timeout_ms = 600;
    auto tool = MakeWebFetchTool(settings, net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", redirector.url()}}, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text.find("final") == std::string::npos);
}

TEST_CASE("web_fetch: a redirect to another host is handed back, not followed",
          "[tools_web][fetch]") {
    // Permission was decided for this host; the other host's fetch must be
    // its own gated call. (127.0.0.1 -> localhost: same machine, other host.)
    LoopbackServer redirector({HttpResponseOf(302, "Found", "text/plain", "",
                                              {"Location: http://localhost:9/elsewhere"})});
    auto tool = MakeWebFetchTool(LocalSettings(), net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", redirector.url()}}, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text.find("to another host: http://localhost:9/elsewhere") !=
          std::string::npos);
}

TEST_CASE("ResolveReference: RFC 3986's reference resolution examples", "[tools_web][url_policy]") {
    // Section 5.4, against its base "http://a/b/c/d;p?q".
    const std::string base = "http://a/b/c/d;p?q";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"g", "http://a/b/c/g"},          {"./g", "http://a/b/c/g"},
        {"g/", "http://a/b/c/g/"},        {"/g", "http://a/g"},
        {"//g", "http://g"},              {"?y", "http://a/b/c/d;p?y"},
        {"g?y", "http://a/b/c/g?y"},      {"#s", "http://a/b/c/d;p?q#s"},
        {"", "http://a/b/c/d;p?q"},       {".", "http://a/b/c/"},
        {"..", "http://a/b/"},            {"../g", "http://a/b/g"},
        {"../../g", "http://a/g"},        {"../../../../g", "http://a/g"},
        {"/./g", "http://a/g"},           {"g/../h", "http://a/b/c/h"},
        {"g;x=1/../y", "http://a/b/c/y"}, {"g?y/./x", "http://a/b/c/g?y/./x"},
        {"https://other/x/../y", "https://other/y"},
    };
    for (const auto& [reference, expected] : cases) {
        INFO(reference);
        CHECK(ResolveReference(base, reference) == expected);
    }
    // A base with an authority and no path merges under "/".
    CHECK(ResolveReference("http://a", "g") == "http://a/g");
    // Dot segments do not make a host out of a path.
    CHECK_FALSE(ResolveReference(base, "http:/..//evil/x").has_value());
    CHECK(ResolveReference(base, "/..//evil/x") == "http://a//evil/x");
    CHECK_FALSE(ResolveReference("not a url", "/g").has_value());
}

TEST_CASE("web_fetch: a relative redirect is resolved against the URL that answered it",
          "[tools_web][fetch]") {
    // One server answers both hops, so each relative form stays on its host.
    const auto follow = [](const std::string& location, const std::string& from_path) {
        LoopbackServer server({HttpResponseOf(302, "Found", "text/plain", "", {"Location: " + location}),
                               HttpResponseOf(200, "OK", "text/plain", "final")});
        const std::string start = server.url(from_path);
        auto tool = MakeWebFetchTool(LocalSettings(), net::HttpClient{});
        auto ctx = Context();
        const auto result = tool->execute({{"url", start}}, ctx);
        INFO(result.content_text);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text == "final");
        const auto heads = server.requests();
        REQUIRE(heads.size() == 2);
        const auto line_end = heads[1].find("\r\n");
        return heads[1].substr(0, line_end);
    };
    CHECK(follow("/login", "/dir/page") == "GET /login HTTP/1.1");
    CHECK(follow("next", "/dir/page") == "GET /dir/next HTTP/1.1");
    CHECK(follow("../up", "/dir/sub/page") == "GET /dir/up HTTP/1.1");
    CHECK(follow("?page=2", "/dir/page?page=1") == "GET /dir/page?page=2 HTTP/1.1");
}

TEST_CASE("web_fetch: a scheme-relative redirect to the same host is followed",
          "[tools_web][fetch]") {
    LoopbackServer server({HttpResponseOf(200, "OK", "text/plain", "final")});
    const std::string same_host = server.url("/x").substr(std::string("http:").size());
    LoopbackServer redirector(
        {HttpResponseOf(302, "Found", "text/plain", "", {"Location: " + same_host})});
    auto tool = MakeWebFetchTool(LocalSettings(), net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", redirector.url()}}, ctx);
    INFO(result.content_text);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "final");
}

TEST_CASE("web_fetch: a relative redirect that names another host is handed back",
          "[tools_web][fetch]") {
    LoopbackServer redirector({HttpResponseOf(302, "Found", "text/plain", "",
                                              {"Location: //localhost:9/elsewhere"})});
    auto tool = MakeWebFetchTool(LocalSettings(), net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", redirector.url()}}, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text.find("to another host: http://localhost:9/elsewhere") !=
          std::string::npos);
    CHECK(redirector.requests().size() == 1);
}

TEST_CASE("web_fetch: relative redirects count against the hop limit", "[tools_web][fetch]") {
    const auto again = HttpResponseOf(302, "Found", "text/plain", "", {"Location: /again"});
    LoopbackServer server({again, again, again});
    auto settings = LocalSettings();
    settings.fetch_max_redirects = 2;
    auto tool = MakeWebFetchTool(settings, net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", server.url()}}, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text.find("too many redirects (2)") != std::string::npos);
    CHECK(server.requests().size() == 3);
}

TEST_CASE("web_fetch: a redirect to a non-http(s), hostless or empty target is not followed",
          "[tools_web][fetch]") {
    for (const std::string location : {"ftp://example.com/x", "http:/x", ""}) {
        INFO(location);
        LoopbackServer server(
            {HttpResponseOf(302, "Found", "text/plain", "", {"Location: " + location})});
        auto tool = MakeWebFetchTool(LocalSettings(), net::HttpClient{});
        auto ctx = Context();
        const auto result = tool->execute({{"url", server.url()}}, ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("no http(s) Location") != std::string::npos);
        CHECK(server.requests().size() == 1);
    }
}

TEST_CASE("web_fetch: a loopback URL is refused before any request is made",
         "[tools_web][fetch]") {
    auto tool = MakeWebFetchTool(WebSettings{}, net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", "http://127.0.0.1:1/"}}, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text.find("refused") != std::string::npos);
}

TEST_CASE("web_fetch: behind an environment proxy a name is fetched through it",
          "[tools_web][fetch][proxy]") {
    // Regression: a pinned fetch set no proxy, so behind a mandatory proxy
    // every fetch failed. The name need not resolve here: the proxy does it.
    LoopbackServer proxy_server({HttpResponseOf(200, "OK", "text/plain", "via proxy")});
    const minimal::testing::ProxyEnv clean;
    const minimal::testing::ScopedEnv proxy("http_proxy", proxy_server.url("").c_str());
    auto tool = MakeWebFetchTool(WebSettings{}, net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", "http://far.invalid/page"}}, ctx);
    INFO(result.content_text);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "via proxy");
    const auto heads = proxy_server.requests();
    REQUIRE(heads.size() == 1);
    CHECK(heads[0].starts_with("GET http://far.invalid/page "));
}

TEST_CASE("web_fetch: allow_private_hosts opts a loopback target back in",
         "[tools_web][fetch]") {
    LoopbackServer server({HttpResponseOf(200, "OK", "text/plain", "local")});
    WebSettings settings;
    settings.fetch_allow_private_hosts = true;
    auto tool = MakeWebFetchTool(settings, net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", server.url()}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "local");
}

TEST_CASE("web_fetch: a binary content-type is refused, not dumped as text",
          "[tools_web][fetch]") {
    // Regression: a binary body (image, PDF, archive, ...) returned "as
    // text" ends up as raw bytes or U+FFFD junk in the model's context;
    // this tool has no rendering or extraction for it.
    LoopbackServer server({HttpResponseOf(200, "OK", "image/png", "\x89PNG\r\n\x1a\n")});
    auto tool = MakeWebFetchTool(LocalSettings(), net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"url", server.url()}}, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text.find("image/png") != std::string::npos);
}

TEST_CASE("web_fetch: 'url' is required", "[tools_web][fetch]") {
    auto tool = MakeWebFetchTool(WebSettings{}, net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute(nlohmann::json::object(), ctx);
    CHECK(result.is_error);
}

// The spill tests get a project root of their own so the file lands somewhere
// observable and contained, not in the shared temp root Context() uses.
TEST_CASE("web_fetch: an oversized response is truncated, and the full text is spilled",
          "[tools_web][fetch]") {
    const std::string body(10000, 'x');
    LoopbackServer server({HttpResponseOf(200, "OK", "text/plain", body)});
    WebSettings settings = LocalSettings();
    settings.fetch_default_max_bytes = 1000;
    auto tool = MakeWebFetchTool(settings, net::HttpClient{});

    const minimal::testing::TempDir tmp;
    const auto& root = tmp.path();
    auto ctx = Context();
    ctx.project_root = root;

    const auto result = tool->execute({{"url", server.url()}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.substr(0, 1000) == std::string(1000, 'x'));
    CHECK(result.content_text.find("the first 1000 of 10000 bytes (the default; pass max_bytes for more, up to ") != std::string::npos);

    // The footer names a project-relative path, and that file holds the FULL
    // text -- exactly what `read` would page into.
    const auto start = result.content_text.find(".minimal/tool-output/");
    REQUIRE(start != std::string::npos);
    const auto end = result.content_text.find(" --", start);
    REQUIRE(end != std::string::npos);
    std::ifstream spill(root / result.content_text.substr(start, end - start));
    const std::string spilled((std::istreambuf_iterator<char>(spill)),
                              std::istreambuf_iterator<char>());
    CHECK(spilled == body);
}

TEST_CASE("web_fetch: truncation backs up to a UTF-8 boundary, never splits a codepoint",
          "[tools_web][fetch]") {
    // Regression: a raw byte cut could land inside a multi-byte UTF-8
    // sequence, emitting an invalid trailing byte into the model's context.
    const std::string euro = "\xE2\x82\xAC";  // one 3-byte codepoint
    const std::string body = std::string(9, 'x') + euro + std::string(100, 'y');
    LoopbackServer server({HttpResponseOf(200, "OK", "text/plain", body)});
    WebSettings settings = LocalSettings();
    settings.fetch_default_max_bytes = 10;  // cuts right after the euro's first byte
    auto tool = MakeWebFetchTool(settings, net::HttpClient{});

    const minimal::testing::TempDir tmp;
    const auto& root = tmp.path();
    auto ctx = Context();
    ctx.project_root = root;

    const auto result = tool->execute({{"url", server.url()}}, ctx);
    CHECK_FALSE(result.is_error);
    // The whole partial codepoint is dropped, not a truncated prefix of it.
    CHECK(result.content_text.substr(0, 9) == std::string(9, 'x'));
    CHECK(result.content_text.find('\xE2') == std::string::npos);
    // Regression: the footer claimed the cap's 10 bytes, not the 9 shown.
    CHECK(result.content_text.find("the first 9 of 112 bytes") != std::string::npos);
}

TEST_CASE("web_fetch: a response under the cap is returned whole, with no spill",
          "[tools_web][fetch]") {
    LoopbackServer server({HttpResponseOf(200, "OK", "text/plain", "hello world")});
    WebSettings settings = LocalSettings();
    settings.fetch_default_max_bytes = 100000;
    auto tool = MakeWebFetchTool(settings, net::HttpClient{});

    const minimal::testing::TempDir tmp;
    const auto& root = tmp.path();
    auto ctx = Context();
    ctx.project_root = root;

    const auto result = tool->execute({{"url", server.url()}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "hello world");
    CHECK_FALSE(std::filesystem::exists(root / ".minimal"));
}

TEST_CASE("web_fetch: max_bytes is honoured, clamped, and type-checked",
          "[tools_web][fetch]") {
    const std::string body(10000, 'y');
    LoopbackServer server({HttpResponseOf(200, "OK", "text/plain", body)});

    const minimal::testing::TempDir tmp;
    const auto& root = tmp.path();
    auto ctx = Context();
    ctx.project_root = root;

    WebSettings settings = LocalSettings();
    settings.fetch_default_max_bytes = 400;
    settings.fetch_max_bytes = 500;
    auto tool = MakeWebFetchTool(settings, net::HttpClient{});

    SECTION("a smaller value wins over the default") {
        const auto result = tool->execute({{"url", server.url()}, {"max_bytes", 200}}, ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text.substr(0, 200) == std::string(200, 'y'));
        CHECK(result.content_text.find("the first 200 of 10000 bytes.") != std::string::npos);
    }
    SECTION("zero means the ceiling, not everything") {
        const auto result = tool->execute({{"url", server.url()}, {"max_bytes", 0}}, ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text.find("the first 500 of 10000 bytes (the ceiling)") != std::string::npos);
    }
    SECTION("a value past the ceiling is clamped, not honoured") {
        const auto result = tool->execute({{"url", server.url()}, {"max_bytes", 99999}}, ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text.find("the first 500 of 10000 bytes (asked for 99999; capped at the ceiling)") != std::string::npos);
    }
    SECTION("a non-integer is a named error") {
        const auto result = tool->execute({{"url", server.url()}, {"max_bytes", "lots"}}, ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("'max_bytes' must be an integer") != std::string::npos);
    }
}

TEST_CASE("web_fetch and web_search are governed by the plugin's host model",
          "[tools_web][fetch]") {
    // Reaching the network is judged per host, by the plugin's own model --
    // a web tool no model claimed would fall back to a bare ask.
    const auto model = MakeHostPermissionModel(WebSettings{});
    CHECK(model->Claims(MakeWebFetchTool(WebSettings{}, net::HttpClient{})->spec().name));
    CHECK(model->Claims(MakeWebSearchTool(WebSettings{}, net::HttpClient{})->spec().name));
}

// ---------------------------------------------------------------------------
// web_search
// ---------------------------------------------------------------------------
//
// The host's half: everything but the search API's wire shape, which is a
// backend plugin's (search-searxng & co., each with its own tests). A
// stand-in backend speaks the simplest shape there is:
//   GET|POST <url>?q=<query>&count=<n>  (options.method; POST also as a body)
//   {"results": [{"title", "url", "snippet"}], "degraded": "..."}

namespace {

class RowsBackend final : public SearchBackend {
public:
    void ValidateOptions(config::Reader& options) const override {
        (void)options.Enum("method", "get", {"get", "post"});
        (void)options.Bool("elsewhere", false);
        (void)options.Bool("need_key", false);
        (void)options.Enum("swap", "none", {"none", "scheme", "port"});
        (void)options.Bool("throws", false);
        (void)options.Bool("no_key_option", false);
        (void)options.Bool("refuse_url", false);
        options.Finish();
    }

    SearchRequest BuildRequest(const SearchQuery& query,
                               const SearchEndpoint& endpoint) const override {
        if (endpoint.options.value("need_key", false) && endpoint.key.empty()) {
            throw std::runtime_error("search.api_key: rows needs a key");
        }
        if (endpoint.options.value("no_key_option", false)) {
            throw std::runtime_error("search.options.no_key_option: rows refuses this");
        }
        if (endpoint.options.value("refuse_url", false)) {
            throw std::runtime_error("search.api_url: rows cannot search there");
        }
        if (endpoint.key == "bad\nkey") {
            // A wrongly formed key: refused unsent, and never quoted.
            throw std::runtime_error("search.api_key: the key has the wrong form");
        }
        SearchRequest request;
        request.url = endpoint.options.value("elsewhere", false) ? "http://elsewhere.example/"
                                                                 : endpoint.url;
        // The same host, reached another way: cleartext, or another port.
        const std::string swap = endpoint.options.value("swap", "none");
        if (swap == "scheme" && request.url.rfind("https://", 0) == 0) {
            request.url = "http://" + request.url.substr(std::string("https://").size());
        } else if (swap == "port") {
            const auto colon = request.url.rfind(':');
            request.url = request.url.substr(0, colon) + ":1/";
        }
        request.url += "?q=" + query.query + "&count=" + std::to_string(query.max_results);
        if (!endpoint.key.empty()) request.headers.push_back({"X-Key", endpoint.key});
        if (endpoint.options.value("method", "get") == "post") {
            request.method = SearchMethod::kPost;
            request.headers.push_back({"Content-Type", "application/json"});
            request.body = nlohmann::json{{"query", query.query}}.dump();
        }
        return request;
    }

    SearchOutcome ParseResponse(int status, const std::vector<net::HttpHeader>& /*headers*/,
                                std::string_view body) const override {
        if (body.find("\"throw\"") != std::string_view::npos) {
            throw std::runtime_error("a backend bug quoting the body: secret body text");
        }
        if (status != 200) {
            const auto kind = status == 401   ? SearchErrorKind::kAuth
                              : status == 402 ? SearchErrorKind::kBilling
                              : status == 429 ? SearchErrorKind::kRate
                              : status >= 500 ? SearchErrorKind::kServer
                                              : SearchErrorKind::kBadRequest;
            if (body.find("\"long\"") != std::string_view::npos) {
                return SearchError{kind, "HTTP " + std::to_string(status) + "\n" +
                                             std::string(4096, 'x')};
            }
            if (body.find("\"hint\"") != std::string_view::npos) {
                return SearchError{kind, "HTTP " + std::to_string(status),
                                   "search.options.method may be wrong for this API"};
            }
            return SearchError{kind, "HTTP " + std::to_string(status)};
        }
        const auto parsed = nlohmann::json::parse(body, nullptr, false);
        if (!parsed.is_object() || !parsed.contains("results")) {
            return SearchError{SearchErrorKind::kShape, "no results array"};
        }
        SearchResults results;
        for (const auto& row : parsed.at("results")) {
            results.rows.push_back({row.value("title", ""), row.value("url", ""),
                                    row.value("snippet", "")});
        }
        results.degraded = parsed.value("degraded", "");
        return results;
    }
};

// The registry a running server's would be, with the stand-in loaded as
// "rows" (and "other", so an unknown name has a list to show).
const plugins::ServiceRegistry* Backends() {
    static RowsBackend rows;
    static RowsBackend other;
    static const auto* services = [] {
        auto* registry = new plugins::ServiceRegistry();
        registry->Provide("tools-web.search.rows", &rows);
        registry->Provide("tools-web.search.other", &other);
        registry->Seal();
        return registry;
    }();
    return services;
}

WebSettings RowsSettings(const std::string& url, nlohmann::json options = nlohmann::json::object()) {
    WebSettings settings;
    settings.search_api_url = url;
    settings.search_backend = "rows";
    settings.search_options = std::move(options);
    return settings;
}

tools::ToolResult Search(const WebSettings& settings, const nlohmann::json& input = {{"query", "q"}}) {
    auto tool = MakeWebSearchTool(settings, net::HttpClient{}, Backends());
    auto ctx = Context();
    return tool->execute(input, ctx);
}

// One web_search call against an API answering `body`.
tools::ToolResult SearchAgainst(const std::string& body) {
    LoopbackServer server({HttpResponseOf(200, "OK", "application/json", body)});
    return Search(RowsSettings(server.url()));
}

const SearchBackend& Rows() {
    return *static_cast<const SearchBackend*>(Backends()->Find("tools-web.search.rows"));
}

// The operator's text for a search that fails before anything is sent.
SearchFailure PrepareFailure(const WebSettings& settings) {
    auto prepared = PrepareSearch(Rows(), settings, SearchQuery{"q", 1});
    REQUIRE(std::holds_alternative<SearchFailure>(prepared));
    return std::get<SearchFailure>(std::move(prepared));
}

// What a model is told when search cannot run in this setup (no executor
// behind the test context: the tool reference reads as its plain name).
const std::string kUnavailableText =
    "web_search: web search is not available in this setup -- use web_fetch on a known URL, or "
    "tell the user";

// Config detail the model must never read (docs/PLUGINS.md, "What a tool
// tells the model"): config files, setting names, backend names, secret
// references. The stand-in backends are "rows" and "other".
void CheckNoConfigDetail(const std::string& text) {
    CAPTURE(text);
    for (const char* leak : {"plugins.d", ".json", "search.", "api_key", "api_url", "options",
                             "backend", "secret:", "env:", "rows", "other", "available:",
                             "127.0.0.1"}) {
        CAPTURE(leak);
        CHECK(text.find(leak) == std::string::npos);
    }
}

using minimal::testing::LogCapture;

}  // namespace

TEST_CASE("web_search: unconfigured, it points the model elsewhere, not at the config",
          "[tools_web][search]") {
    // The plugin withholds the tool without search.api_url; this is the guard
    // behind that, and it must not invite the model to edit plugins.d.
    auto tool = MakeWebSearchTool(WebSettings{}, net::HttpClient{});
    auto ctx = Context();
    const auto result = tool->execute({{"query", "test"}}, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text == kUnavailableText);
    CheckNoConfigDetail(result.content_text);
    CheckNoConfigDetail(tool->spec().definition.description);
}

TEST_CASE("web_search: a configured backend's results are formatted", "[tools_web][search]") {
    const auto result = SearchAgainst(
        R"({"results":[{"title":"Example","url":"https://example.com","snippet":"a page"}]})");
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "1. Example\nhttps://example.com\na page\n\n");
}

TEST_CASE("web_search: a row with no URL is dropped; one with no title shows its URL",
          "[tools_web][search]") {
    const auto result = SearchAgainst(
        R"({"results":[{"title":"Nowhere","snippet":"x"},
                       {"url":"https://example.com/untitled"},
                       {"title":"Kept","url":"https://example.com/kept"}]})");
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "1. https://example.com/untitled\nhttps://example.com/untitled\n\n"
                                 "2. Kept\nhttps://example.com/kept\n\n");
}

TEST_CASE("web_fetch's description claims no refusal a proxy would not make, naming no config",
          "[tools_web][fetch]") {
    // "Hosts that resolve to a non-public address are refused" held only for
    // a direct fetch: through a proxy (the server's environment picks one,
    // per URL; the description is one text) only an address literal is
    // checked. The description says what is true either way, and names
    // neither the proxy nor the setting that lifts the check.
    const std::string description =
        MakeWebFetchTool(WebSettings{}, net::HttpClient{})->spec().definition.description;
    CAPTURE(description);
    CHECK(description.find("may be refused") != std::string::npos);
    for (const char* leak : {"resolv", "proxy", "operator", "allow", "plugins.d", ".json",
                             "setting", "config"}) {
        CAPTURE(leak);
        CHECK(description.find(leak) == std::string::npos);
    }
}

TEST_CASE("web tool definitions do not depend on the config", "[tools_web]") {
    // The limits apply live; the definitions sit in every cached prompt prefix.
    WebSettings changed = RowsSettings("http://example.com/", {{"method", "post"}});
    changed.fetch_default_max_bytes = 11;
    changed.fetch_max_bytes = 22;
    changed.search_default_max_results = 3;
    changed.search_max_results = 4;
    const auto same = [](const auto& a, const auto& b) {
        return a->spec().definition.description == b->spec().definition.description &&
               a->spec().definition.input_schema == b->spec().definition.input_schema;
    };
    CHECK(same(MakeWebFetchTool(WebSettings{}, net::HttpClient{}),
               MakeWebFetchTool(changed, net::HttpClient{})));
    CHECK(same(MakeWebSearchTool(WebSettings{}, net::HttpClient{}),
               MakeWebSearchTool(changed, net::HttpClient{}, Backends())));
}

TEST_CASE("web_search: a request over the cap says so, and the backend is asked for the cap",
          "[tools_web][search]") {
    LoopbackServer server({HttpResponseOf(
        200, "OK", "application/json",
        R"({"results":[{"title":"Example","url":"https://example.com","snippet":"a page"}]})")});
    WebSettings settings = RowsSettings(server.url());
    settings.search_max_results = 3;
    const auto result = Search(settings, {{"query", "q"}, {"max_results", 50}});
    CHECK(result.content_text.find("[asked for 50 results; capped at 3]") != std::string::npos);
    CHECK(server.requests().at(0).find("count=3 ") != std::string::npos);
}

TEST_CASE("web_search: only max_results rows are shown, whatever the API returns",
          "[tools_web][search]") {
    LoopbackServer server({HttpResponseOf(
        200, "OK", "application/json",
        R"({"results":[{"url":"https://e.com/1"},{"url":"https://e.com/2"},{"url":"https://e.com/3"}]})")});
    const auto result = Search(RowsSettings(server.url()), {{"query", "q"}, {"max_results", 2}});
    CHECK(result.content_text.find("e.com/2") != std::string::npos);
    CHECK(result.content_text.find("e.com/3") == std::string::npos);
}

TEST_CASE("web_search: a capped request with no results still says it was capped",
          "[tools_web][search]") {
    // The description promises the note; the empty path returned a bare
    // "no results", hiding that the count asked for was not the one used.
    LoopbackServer server({HttpResponseOf(200, "OK", "application/json", R"({"results":[]})")});
    WebSettings settings = RowsSettings(server.url());
    settings.search_max_results = 3;
    const auto result = Search(settings, {{"query", "q"}, {"max_results", 50}});
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "no results\n[asked for 50 results; capped at 3]\n");
}

TEST_CASE("web_search: a swapped live config applies from the next call", "[tools_web][search]") {
    // What minimal_plugin_reconfigure does: Set on the cell both tools read.
    LoopbackServer server({HttpResponseOf(
        200, "OK", "application/json",
        R"({"results":[{"title":"Example","url":"https://example.com","snippet":"a page"}]})")});
    auto live = std::make_shared<common::LiveValue<WebSettings>>(WebSettings{});
    auto tool = MakeWebSearchTool(live, net::HttpClient{}, Backends());
    auto ctx = Context();
    CHECK(tool->execute({{"query", "q"}}, ctx).is_error);  // unconfigured

    live->Set(RowsSettings(server.url()));
    const auto result = tool->execute({{"query", "q"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("Example") != std::string::npos);
}

TEST_CASE("web_search: 'query' is required", "[tools_web][search]") {
    // Against a live server, so a dropped check would show as a request
    // rather than pass as a transport failure.
    LoopbackServer server({HttpResponseOf(200, "OK", "application/json", R"({"results":[]})")});
    for (const nlohmann::json& input :
         {nlohmann::json::object(), nlohmann::json{{"query", 42}}, nlohmann::json{{"query", nullptr}},
          nlohmann::json{{"query", nlohmann::json::array({"q"})}}}) {
        CAPTURE(input.dump());
        const auto result = Search(RowsSettings(server.url()), input);
        CHECK(result.is_error);
        CHECK(result.content_text == "web_search: 'query' is required");
    }
    // The backends are promised a non-empty query.
    for (const char* blank : {"", " ", "\t\n"}) {
        CAPTURE(blank);
        const auto result = Search(RowsSettings(server.url()), {{"query", blank}});
        CHECK(result.is_error);
        CHECK(result.content_text == "web_search: 'query' is empty");
    }
    CHECK(server.requests().empty());
}

TEST_CASE("web_search: max_results is a positive int, refused otherwise and never sent",
          "[tools_web][search]") {
    LoopbackServer server({HttpResponseOf(200, "OK", "application/json", R"({"results":[]})")});
    const auto refused = [&](const nlohmann::json& max_results) {
        const auto result =
            Search(RowsSettings(server.url()), {{"query", "q"}, {"max_results", max_results}});
        CHECK(result.is_error);
        return result.content_text;
    };
    // The schema's "0 or negative: an error".
    for (const nlohmann::json& low : {nlohmann::json(0), nlohmann::json(-1),
                                      nlohmann::json(std::numeric_limits<std::int64_t>::min())}) {
        CAPTURE(low.dump());
        CHECK(refused(low) == "web_search: 'max_results' is out of range");
    }
    // Past int: refused, not truncated or wrapped into range by the clamp.
    for (const nlohmann::json& high :
         {nlohmann::json(std::int64_t{std::numeric_limits<int>::max()} + 1),
          nlohmann::json(std::int64_t{1} << 40), nlohmann::json(std::numeric_limits<std::uint64_t>::max())}) {
        CAPTURE(high.dump());
        CHECK(refused(high) == "web_search: 'max_results' is out of range");
    }
    // Not an integer: refused, not defaulted.
    for (const nlohmann::json& odd : {nlohmann::json(2.5), nlohmann::json(3.0), nlohmann::json("5"),
                                      nlohmann::json(nullptr), nlohmann::json(true)}) {
        CAPTURE(odd.dump());
        CHECK(refused(odd) == "web_search: 'max_results' must be an integer");
    }
    CHECK(server.requests().empty());
}

TEST_CASE("web_search: a degraded backend's note is shown, and replaces a bare 'no results'",
          "[tools_web][search]") {
    const auto some = SearchAgainst(
        R"json({"results":[{"title":"Example","url":"https://example.com","snippet":"a page"}],
                "degraded":"duckduckgo (CAPTCHA), google (timeout)"})json");
    CHECK_FALSE(some.is_error);
    CHECK(some.content_text == "1. Example\nhttps://example.com\na page\n\n"
                               "[degraded: duckduckgo (CAPTCHA), google (timeout)]\n");

    // A bare "no results" tells the model nothing exists; here the backend
    // could not look.
    const auto none = SearchAgainst(R"json({"results":[],"degraded":"duckduckgo (CAPTCHA)"})json");
    CHECK_FALSE(none.is_error);
    CHECK(none.content_text == "no results -- search backend degraded: duckduckgo (CAPTCHA); "
                               "results may be missing, retry later");

    CHECK(SearchAgainst(R"({"results":[]})").content_text == "no results");
}

TEST_CASE("web_search: a backend no plugin provides is the operator's to read, not the model's",
          "[tools_web][search]") {
    LoopbackServer server({HttpResponseOf(200, "OK", "application/json", R"({"results":[]})")});
    WebSettings settings = RowsSettings(server.url());
    settings.search_backend = "brave";
    LogCapture log;
    const auto result = Search(settings);
    CHECK(result.is_error);
    CHECK(result.content_text == kUnavailableText);
    CheckNoConfigDetail(result.content_text);
    CHECK(result.content_text.find("brave") == std::string::npos);
    CHECK(server.requests().empty());
    // The operator's text names it, and the backends that are loaded.
    const std::string problem =
        "search backend 'brave' is not provided by any loaded plugin (available: other, rows; a "
        "backend is the search-<name> plugin)";
    CHECK(log.Count(problem) == 1);
    std::string found;
    CHECK(FindSearchBackend(Backends(), "brave", found) == nullptr);
    CHECK(found == problem);

    // No registry at all (the backend's plugin cannot have loaded).
    CHECK(FindSearchBackend(nullptr, "brave", found) == nullptr);
    CHECK_THAT(found, Catch::Matchers::ContainsSubstring("(available: none;"));
    auto tool = MakeWebSearchTool(settings, net::HttpClient{});
    auto ctx = Context();
    CHECK(tool->execute({{"query", "q"}}, ctx).content_text == kUnavailableText);
}

TEST_CASE("web_search: a config problem is logged once, not on every call",
          "[tools_web][search]") {
    WebSettings settings = RowsSettings("http://127.0.0.1:1/");
    settings.search_backend = "brave";
    auto tool = MakeWebSearchTool(settings, net::HttpClient{}, Backends());
    auto ctx = Context();
    LogCapture log;
    for (int call = 0; call < 3; ++call) {
        CHECK(tool->execute({{"query", "q"}}, ctx).content_text == kUnavailableText);
    }
    CHECK(log.Count("search backend 'brave'") == 1);
    CHECK(log.Count("search.backend: ") == 1);
}

TEST_CASE("web_search: the backend's options are validated before each search",
          "[tools_web][search]") {
    LoopbackServer server({HttpResponseOf(200, "OK", "application/json", R"({"results":[]})")});
    const auto result = Search(RowsSettings(server.url(), {{"methd", "post"}}));
    CHECK(result.is_error);
    // The model is not shown the operator's file or its fields.
    CHECK(result.content_text == kUnavailableText);
    const auto failure = PrepareFailure(RowsSettings(server.url(), {{"methd", "post"}}));
    CHECK(failure.field == "search.options");
    CHECK_THAT(failure.message, Catch::Matchers::ContainsSubstring(
                                    "plugins.d/tools-web.json: search.options.methd: unknown field"));
    CHECK(failure.model == kSearchUnavailable);
    CHECK(server.requests().empty());
}

TEST_CASE("web_search: the key is read per search and handed to the backend",
          "[tools_web][search]") {
    using Catch::Matchers::ContainsSubstring;
    LoopbackServer server({HttpResponseOf(200, "OK", "application/json", R"({"results":[]})")});
    WebSettings settings = RowsSettings(server.url());
    settings.search_api_key = common::SecretHandle::Literal("k3y");
    CHECK_FALSE(Search(settings).is_error);
    CHECK_THAT(server.requests().at(0), ContainsSubstring("X-Key: k3y"));

    // An unset env: reference fails the search, naming the variable, unsent.
    settings.search_api_key =
        ParseWebSettings({{"search", {{"api_key", "env:MINIMAL_TEST_UNSET_VAR_XYZ"}}}}).search_api_key;
    const auto unset = Search(settings);
    CHECK(unset.is_error);
    CHECK(unset.content_text == kUnavailableText);
    CHECK(unset.content_text.find("MINIMAL_TEST_UNSET_VAR_XYZ") == std::string::npos);
    // The variable is the operator's to read.
    const auto unset_failure = PrepareFailure(settings);
    CHECK(unset_failure.field == "search.api_key");
    CHECK_THAT(unset_failure.message, ContainsSubstring("api key:"));
    CHECK_THAT(unset_failure.message, ContainsSubstring("MINIMAL_TEST_UNSET_VAR_XYZ"));

    // A stored secret is read per search: replaced between two calls, the
    // second sends the new value -- and neither result shows either.
    {
        minimal::testing::TempDir dir;
        const auto store = [&](const char* value) {
            std::ofstream(dir.path() / "secrets.json")
                << nlohmann::json{{"search", {{"value", value}}}}.dump();
        };
        config::SecretResolver resolver{dir.path() / "secrets.json"};
        LoopbackServer twice({HttpResponseOf(200, "OK", "application/json", R"({"results":[]})"),
                              HttpResponseOf(200, "OK", "application/json", R"({"results":[]})")});
        WebSettings stored = RowsSettings(twice.url());
        stored.search_api_key = resolver.Bind("secret:search", twice.url());
        store("first-k3y");
        const auto first = Search(stored);
        store("second-k3y");
        const auto second = Search(stored);
        CHECK_THAT(twice.requests().at(0), ContainsSubstring("X-Key: first-k3y"));
        CHECK_THAT(twice.requests().at(1), ContainsSubstring("X-Key: second-k3y"));
        for (const auto* result : {&first, &second}) {
            CHECK(result->content_text.find("k3y") == std::string::npos);
        }
    }

    // Nor does a failing search with a key configured: a refused key, a
    // server error, a transport failure.
    {
        LoopbackServer failing({HttpResponseOf(401, "Unauthorized", "application/json", "{}"),
                                HttpResponseOf(503, "Unavailable", "application/json", "{}")});
        WebSettings keyed = RowsSettings(failing.url());
        keyed.search_api_key = common::SecretHandle::Literal("fail-k3y");
        const auto refused = Search(keyed);
        const auto failed = Search(keyed);
        WebSettings unreachable = RowsSettings("http://127.0.0.1:1/");
        unreachable.search_api_key = common::SecretHandle::Literal("fail-k3y");
        const auto transport = Search(unreachable);
        for (const auto* result : {&refused, &failed, &transport}) {
            CHECK(result->is_error);
            CHECK(result->content_text.find("k3y") == std::string::npos);
            CheckNoConfigDetail(result->content_text);
        }
        CHECK(transport.content_text ==
              "web_search: the search API could not be reached -- retry later, or tell the user "
              "if it keeps failing");
        CHECK_THAT(failing.requests().at(0), ContainsSubstring("X-Key: fail-k3y"));
    }

    // A backend that cannot build a request says why, and nothing is sent.
    const auto keyless = Search(RowsSettings(server.url(), {{"need_key", true}}));
    CHECK(keyless.is_error);
    CHECK(keyless.content_text == kUnavailableText);
    CHECK(PrepareFailure(RowsSettings(server.url(), {{"need_key", true}})).message ==
          "search.api_key: rows needs a key");
    CHECK(server.requests().size() == 1);
}

TEST_CASE("web_search: a POST request goes out with its body and headers",
          "[tools_web][search]") {
    using Catch::Matchers::ContainsSubstring;
    using Catch::Matchers::StartsWith;
    LoopbackServer server({HttpResponseOf(
        200, "OK", "application/json", R"({"results":[{"title":"T","url":"https://e.com"}]})")});
    const auto result = Search(RowsSettings(server.url(), {{"method", "post"}}),
                               {{"query", "zebra"}});
    CHECK_FALSE(result.is_error);
    const std::string request = server.requests().at(0);
    CHECK_THAT(request, StartsWith("POST /?q=zebra&count=5 "));
    CHECK_THAT(request, ContainsSubstring("Content-Type: application/json"));
    // The loopback server records the head only: the body is its length.
    CHECK_THAT(request, ContainsSubstring("Content-Length: " +
                                          std::to_string(std::string(R"({"query":"zebra"})").size())));
}

TEST_CASE("web_search: a classified failure tells the model what to do, in the API's words",
          "[tools_web][search]") {
    const std::pair<int, const char*> cases[] = {
        {401, "the search API refused the key -- tell the user (HTTP 401)"},
        {402, "the search API account cannot pay for searches -- tell the user (HTTP 402)"},
        {429, "the search API is rate limiting -- retry later (HTTP 429)"},
        {400, "the search API refused the request (HTTP 400)"},
        {503, "the search API failed -- retry later (HTTP 503)"},
    };
    for (const auto& [status, message] : cases) {
        CAPTURE(status);
        LoopbackServer server(
            {HttpResponseOf(status, "X", "application/json", R"({"secret":"body text"})")});
        const auto result = Search(RowsSettings(server.url()));
        CHECK(result.is_error);
        CHECK(result.content_text == std::string("web_search: ") + message);
        CheckNoConfigDetail(result.content_text);
    }
    const auto shape = SearchAgainst(R"({"unexpected": true})");
    CHECK(shape.is_error);
    CHECK(shape.content_text ==
          "web_search: the search API's answer was not understood (no results array)");

    // Which backend spoke, and its hint about the setup, are the operator's.
    {
        LoopbackServer server({HttpResponseOf(403, "X", "application/json", R"({"hint":1})")});
        LogCapture log;
        const auto hinted = Search(RowsSettings(server.url()));
        CHECK(hinted.content_text ==
              "web_search: the search API refused the request (HTTP 403)");
        CheckNoConfigDetail(hinted.content_text);
        CHECK(log.Count("search.api_url: the search API refused the request (rows: HTTP 403; "
                        "search.options.method may be wrong for this API)") == 1);
    }

    // The backend's message is its own text: one line, and bounded.
    LoopbackServer server({HttpResponseOf(503, "X", "application/json", R"({"long":1})")});
    const auto bounded = Search(RowsSettings(server.url()));
    CHECK(bounded.content_text.find('\n') == std::string::npos);
    CHECK(bounded.content_text.size() < 1024);

    // A backend that throws, against its contract, fails the search as a
    // shape error -- not the tool call, and not with its exception's text.
    const auto thrown = SearchAgainst(R"({"throw": true})");
    CHECK(thrown.is_error);
    CHECK(thrown.content_text ==
          "web_search: the search API's answer was not understood (HTTP 200; the backend failed "
          "reading the response)");
}

TEST_CASE("web_search: a backend's degraded note is one line and bounded",
          "[tools_web][search]") {
    const auto result = SearchAgainst(nlohmann::json{
        {"results", nlohmann::json::array({{{"title", "T"}, {"url", "https://e.com"}}})},
        {"degraded", "a\n[fake result]\n" + std::string(4096, 'x')}}.dump());
    CHECK_FALSE(result.is_error);
    const auto note = result.content_text.find("[degraded: ");
    REQUIRE(note != std::string::npos);
    CHECK(result.content_text.find("\n[fake result]") == std::string::npos);
    CHECK(result.content_text.size() - note < 1024);
}

TEST_CASE("web_search: a row's fields are one line and bounded; an overlong URL drops the row",
          "[tools_web][search]") {
    // Regression: remote-authored fields went in raw, so a title with
    // newlines rendered a forged result and a huge snippet filled the context.
    const std::string huge(8192, 'x');
    const auto result = SearchAgainst(nlohmann::json{
        {"results",
         nlohmann::json::array({{{"title", "T\n2. Forged"}, {"url", "https://e.com/a"},
                                 {"snippet", huge}},
                                {{"title", "Long"}, {"url", "https://e.com/" + huge}},
                                {{"title", "Kept"}, {"url", "https://e.com/b"}}})}}.dump());
    CHECK_FALSE(result.is_error);
    CAPTURE(result.content_text);
    CHECK(result.content_text.starts_with("1. T 2. Forged\nhttps://e.com/a\nxxx"));
    CHECK(result.content_text.find("\n2. Forged") == std::string::npos);
    CHECK(result.content_text.find("Long") == std::string::npos);
    CHECK(result.content_text.find("2. Kept\nhttps://e.com/b\n\n") != std::string::npos);
    CHECK(result.content_text.size() < 2048);
}

TEST_CASE("web_search: an answer past the response cap is refused, not read",
          "[tools_web][search]") {
    const auto result = SearchAgainst(std::string(3 * common::kMiB, ' '));
    CHECK(result.is_error);
    CHECK(result.content_text.find("could not be read") != std::string::npos);
    // A POST backend's answer too (the transport's own POST cap is 64 MiB).
    LoopbackServer server(
        {HttpResponseOf(200, "OK", "application/json", std::string(3 * common::kMiB, ' '))});
    const auto posted = Search(RowsSettings(server.url(), {{"method", "post"}}));
    CHECK(posted.is_error);
    CHECK(posted.content_text.find("could not be read") != std::string::npos);
}

TEST_CASE("web_search: an api_url with no http(s) origin is blamed, not the backend",
          "[tools_web][search]") {
    const auto failure = PrepareFailure(RowsSettings("localhost:8888/search", {{"elsewhere", true}}));
    CHECK(failure.field == "search.api_url");
    CHECK(failure.message == "not an http(s) URL with a host");
}

TEST_CASE("web_search: a BuildRequest refusal names the setting to the operator, never the key",
          "[tools_web][search]") {
    LoopbackServer server({HttpResponseOf(200, "OK", "application/json", R"({"results":[]})")});
    WebSettings settings = RowsSettings(server.url());
    settings.search_api_key = common::SecretHandle::Literal("bad\nkey");
    LogCapture log;
    const auto bad_key = Search(settings);
    CHECK(bad_key.is_error);
    CHECK(bad_key.content_text == kUnavailableText);
    const auto bad_key_failure = PrepareFailure(settings);
    CHECK(bad_key_failure.field == "search.api_key");
    CHECK(bad_key_failure.message == "search.api_key: the key has the wrong form");
    CHECK(log.Count("search.api_key: search.api_key: the key has the wrong form") == 1);
    CHECK(log.Count("bad\nkey") == 0);

    CHECK(PrepareFailure(RowsSettings(server.url(), {{"no_key_option", true}})).field ==
          "search.options");
    // A refusal about the URL is the URL's, not the key's.
    CHECK(PrepareFailure(RowsSettings(server.url(), {{"refuse_url", true}})).field ==
          "search.api_url");
    for (const auto* options : {R"({"no_key_option": true})", R"({"refuse_url": true})"}) {
        CAPTURE(options);
        CHECK(Search(RowsSettings(server.url(), nlohmann::json::parse(options))).content_text ==
              kUnavailableText);
    }
    CHECK(server.requests().empty());
}

TEST_CASE("web_search: a slow API fails at search.timeout_ms, against search.api_url",
          "[tools_web][search]") {
    LoopbackServer server({HttpResponseOf(200, "OK", "application/json", R"({"results":[]})")},
                          std::chrono::milliseconds(3000));
    WebSettings settings = RowsSettings(server.url());
    settings.search_timeout_ms = 200;
    const auto started = std::chrono::steady_clock::now();
    const auto result = Search(settings);
    CHECK(result.is_error);
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(2500));

    CHECK(result.content_text == "web_search: the search API did not answer in time -- retry later");

    const auto outcome = RunSearch(Rows(), settings, SearchQuery{"q", 1},
                                   std::chrono::milliseconds(200), [] { return false; },
                                   net::HttpClient{});
    REQUIRE(std::holds_alternative<SearchFailure>(outcome));
    CHECK(std::get<SearchFailure>(outcome).field == "search.api_url");
}

TEST_CASE("web_search: a request for another host than api_url's is refused, unsent",
          "[tools_web][search]") {
    // The permission model ruled on search.api_url's host, nothing else.
    LoopbackServer server({HttpResponseOf(200, "OK", "application/json", R"({"results":[]})")});
    const auto result = Search(RowsSettings(server.url(), {{"elsewhere", true}}));
    CHECK(result.is_error);
    CHECK(result.content_text == kUnavailableText);
    CHECK(PrepareFailure(RowsSettings(server.url(), {{"elsewhere", true}})).message ==
          "backend 'rows' built a request for another scheme, host or port than "
          "search.api_url's");
    CHECK(server.requests().empty());

    // The same host is not enough: the key is not sent in cleartext where
    // the operator set https, nor to another port.
    for (const char* swap : {"scheme", "port"}) {
        CAPTURE(swap);
        WebSettings settings = RowsSettings("https://127.0.0.1:8443/search", {{"swap", swap}});
        settings.search_api_key = common::SecretHandle::Literal("k3y");
        CHECK(Search(settings).content_text == kUnavailableText);
        CHECK_THAT(PrepareFailure(settings).message,
                   Catch::Matchers::ContainsSubstring("another scheme, host or port"));
    }
    CHECK(OriginOf("https://Example.com/x") == OriginOf("https://example.com:443/y?z"));
    CHECK(OriginOf("http://example.com/") != OriginOf("https://example.com/"));
    CHECK(OriginOf("https://example.com:8443/") != OriginOf("https://example.com/"));

    const auto scheme = Search(RowsSettings("ftp://127.0.0.1/"));
    CHECK(scheme.is_error);
    CHECK(scheme.content_text == kUnavailableText);
    CHECK_THAT(PrepareFailure(RowsSettings("ftp://127.0.0.1/")).message,
               Catch::Matchers::StartsWith("refused ("));
}

TEST_CASE("web_search: a cancelled turn stops the search", "[tools_web][search]") {
    LoopbackServer server({HttpResponseOf(200, "OK", "application/json", R"({"results":[]})")},
                          std::chrono::milliseconds(3000));
    auto tool = MakeWebSearchTool(RowsSettings(server.url()), net::HttpClient{}, Backends());
    auto ctx = Context();
    const auto started = std::chrono::steady_clock::now();
    ctx.is_cancelled = [started] {
        return std::chrono::steady_clock::now() - started > std::chrono::milliseconds(200);
    };
    const auto result = tool->execute({{"query", "q"}}, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text == "web_search: cancelled");
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(2500));
}

// ---------------------------------------------------------------------------
// web_settings
// ---------------------------------------------------------------------------

TEST_CASE("ParseWebSettings: defaults with an empty config", "[tools_web][settings]") {
    const auto settings = ParseWebSettings(nlohmann::json::object());
    CHECK(settings.fetch_timeout_ms == 15000);
    CHECK(settings.fetch_allow_private_hosts == false);
    CHECK(settings.fetch_default_max_bytes == 65536);
    CHECK(settings.fetch_max_bytes == 262144);
    CHECK(settings.search_api_url.empty());
}

TEST_CASE("ParseWebSettings: an unknown field is a named error at either level",
          "[tools_web][settings]") {
    CHECK_THROWS_WITH(ParseWebSettings({{"serch", nlohmann::json::object()}}),
                      Catch::Matchers::ContainsSubstring("plugins.d/tools-web.json: serch: unknown field"));
    CHECK_THROWS_WITH(ParseWebSettings({{"search", {{"api_key_env", "K"}}}}),
                      Catch::Matchers::ContainsSubstring(
                          "plugins.d/tools-web.json: search.api_key_env: unknown field"));
}

TEST_CASE("ParseWebSettings: a fetch.max_bytes below the default is refused",
          "[tools_web][settings]") {
    const nlohmann::json config = {{"fetch", {{"default_max_bytes", 1024}, {"max_bytes", 512}}}};
    CHECK_THROWS_WITH(ParseWebSettings(config),
                      Catch::Matchers::ContainsSubstring(
                          "fetch.max_bytes: must not be below fetch.default_max_bytes"));
}

TEST_CASE("ParseWebSettings: a search.max_results below the default is refused",
          "[tools_web][settings]") {
    // Accepted, it capped every search that supplied no max_results and told
    // the model it had asked for more than it was given.
    const nlohmann::json config = {
        {"search", {{"api_url", "http://example.com/search"}, {"backend", "searxng"},
                    {"default_max_results", 10},
                    {"max_results", 3}}}};
    CHECK_THROWS_WITH(ParseWebSettings(config),
                      Catch::Matchers::ContainsSubstring(
                          "search.max_results: must not be below search.default_max_results"));
    // Equal is consistent: the default is the ceiling.
    const nlohmann::json equal = {
        {"search", {{"api_url", "http://example.com/search"}, {"backend", "searxng"},
                    {"default_max_results", 3},
                    {"max_results", 3}}}};
    CHECK(ParseWebSettings(equal).search_max_results == 3);
    // Without an api_url there is no web_search: the pair is not checked, so
    // a config that sets them ahead of an api_url still loads.
    const nlohmann::json no_backend = {
        {"search", {{"default_max_results", 10}, {"max_results", 3}}}};
    CHECK(ParseWebSettings(no_backend).search_max_results == 3);
}

TEST_CASE("ParseWebSettings: reads fetch.* and search.*", "[tools_web][settings]") {
    const nlohmann::json config = {
        {"fetch", {{"timeout_ms", 5000}, {"max_redirects", 2}, {"allow_private_hosts", true}}},
        {"search", {{"api_url", "http://example.com/search"}, {"backend", "searxng"},
                    {"default_max_results", 3}}}};
    const auto settings = ParseWebSettings(config);
    CHECK(settings.fetch_timeout_ms == 5000);
    CHECK(settings.fetch_max_redirects == 2);
    CHECK(settings.fetch_allow_private_hosts == true);
    CHECK(settings.search_api_url == "http://example.com/search");
    CHECK(settings.search_default_max_results == 3);
}

TEST_CASE("ParseWebSettings: an unset env: search.api_key binds and fails per use",
          "[tools_web][settings]") {
    const nlohmann::json config = {{"search", {{"api_key", "env:MINIMAL_TEST_UNSET_VAR_XYZ"}}}};
    const auto settings = ParseWebSettings(config);
    CHECK_THROWS_WITH(settings.search_api_key.Get(),
                      Catch::Matchers::ContainsSubstring("MINIMAL_TEST_UNSET_VAR_XYZ"));
    CHECK_THROWS_AS(ParseWebSettings({{"search", {{"api_key", "secrets:typo"}}}}),
                    std::runtime_error);
}

TEST_CASE("ParseWebSettings: a fractional or absurdly large value is refused, never wrapped",
          "[tools_web][settings]") {
    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(ParseWebSettings(nlohmann::json{{"fetch", {{"timeout_ms", 1500.7}}}}),
                      ContainsSubstring("fetch.timeout_ms: must be an integer"));
    CHECK_THROWS_WITH(
        ParseWebSettings(nlohmann::json{{"fetch", {{"max_redirects", 4294967297LL}}}}),
        ContainsSubstring("fetch.max_redirects: must be at most"));
}

TEST_CASE("ParseWebSettings: search.backend is required with api_url; options are the backend's",
          "[tools_web][settings]") {
    using Catch::Matchers::ContainsSubstring;
    const nlohmann::json url = "http://example.com/search";
    CHECK_THROWS_WITH(ParseWebSettings({{"search", {{"api_url", url}}}}),
                      ContainsSubstring("plugins.d/tools-web.json: search.backend: required with "
                                        "search.api_url"));
    const auto settings = ParseWebSettings(
        {{"search", {{"api_url", url}, {"backend", "searxng"}, {"options", {{"auth", "basic"}}}}}});
    CHECK(settings.search_backend == "searxng");
    CHECK(settings.search_options == nlohmann::json{{"auth", "basic"}});
    // Read by the backend, not here: any object parses.
    CHECK(ParseWebSettings({{"search", {{"api_url", url}, {"backend", "x"}}}}).search_options ==
          nlohmann::json::object());
    CHECK_THROWS_WITH(
        ParseWebSettings({{"search", {{"api_url", url}, {"backend", "x"}, {"options", "basic"}}}}),
        ContainsSubstring("search.options: must be an object"));
    // The host's own auth went with the API shape it belonged to.
    CHECK_THROWS_WITH(
        ParseWebSettings({{"search", {{"api_url", url}, {"backend", "x"}, {"auth", "basic"}}}}),
        ContainsSubstring("search.auth: unknown field"));
    // Without an API, no backend is needed.
    CHECK(ParseWebSettings({{"search", {{"backend", "x"}}}}).search_api_url.empty());
}

TEST_CASE("tools-web: web_search is registered only with a search.api_url",
          "[tools_web][search][plugin]") {
    // Offered unconfigured, it could only fail -- and its error named the
    // operator's config file, which invited the model to edit it.
    const auto registered = [](const nlohmann::json& config) {
        tools::ToolRegistry tools;
        llm::ProviderFactoryRegistry providers;
        plugins::PluginLoader loader{plugins::HostRegistries{.tools = &tools, .providers = &providers}};
        common::PluginFileCandidate candidate;
        candidate.file = std::filesystem::path(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR) / "tools-web" /
                         "tools-web.so";
        candidate.provenance = common::PluginProvenance::Bundled;
        candidate.enabled = true;
        candidate.config = config;
        const auto records = loader.LoadAll({candidate});
        REQUIRE(records.size() == 1);
        INFO(records.front().error);
        REQUIRE(records.front().error.empty());
        return std::make_pair(tools.Find("web_fetch") != nullptr,
                              tools.Find("web_search") != nullptr);
    };
    CHECK(registered(nlohmann::json::object()) == std::make_pair(true, false));
    // The backend is not looked up at registration: its plugin may load later.
    CHECK(registered(nlohmann::json{{"search", {{"api_url", "http://127.0.0.1:9/search"},
                                                {"backend", "not-loaded"}}}}) ==
          std::make_pair(true, true));
}
