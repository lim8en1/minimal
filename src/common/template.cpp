#include "minimal/common/template.hpp"

#include <filesystem>
#include <ios>
#include <ostream>
#include <streambuf>
#include <utility>

#include <inja/inja.hpp>

namespace minimal::common {
namespace {

std::string WithPosition(const std::string& message, std::size_t line, std::size_t column) {
    if (line == 0) return message;
    return std::to_string(line) + ":" + std::to_string(column) + ": " + message;
}

// Thrown by the include callback: the parser asked for another template.
struct IncludeRefused {};

// The render's output, refusing to grow past its cap. A write that does not
// fit appends nothing and reports a short write, which the stream (its
// exceptions mask set to badbit) turns into a throw -- so the render stops
// there instead of running on into a discarded buffer.
class CappedBuffer final : public std::streambuf {
public:
    explicit CappedBuffer(std::size_t cap) : cap_(cap) {}
    std::string& text() { return text_; }
    bool overflowed() const { return overflowed_; }

protected:
    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch, traits_type::eof())) return traits_type::not_eof(ch);
        const char c = traits_type::to_char_type(ch);
        return xsputn(&c, 1) == 1 ? ch : traits_type::eof();
    }

    std::streamsize xsputn(const char* data, std::streamsize count) override {
        const auto size = static_cast<std::size_t>(count);
        if (size > cap_ - text_.size()) {
            overflowed_ = true;
            return 0;
        }
        text_.append(data, size);
        return count;
    }

private:
    std::size_t cap_;
    std::string text_;
    bool overflowed_ = false;
};

}  // namespace

TemplateError::TemplateError(const std::string& message, std::size_t line, std::size_t column)
    : std::runtime_error(WithPosition(message, line, column)), line_(line), column_(column) {}

struct Template::Compiled {
    std::string source;
    // Shared by every Render, which only reads it: inja 3.5's render_to
    // builds a fresh Renderer holding its configuration by copy and its
    // template and function storage by const reference, and walks `parsed`
    // as const. Nothing else touches it after Compile (no include callback
    // fires at render: includes are refused at parse). mutable only because
    // render_to is not declared const; an inja upgrade rechecks this.
    mutable inja::Environment environment;
    inja::Template parsed;
};

Template::Template() = default;

Template::Template(std::shared_ptr<const Compiled> compiled) : compiled_(std::move(compiled)) {}

Template Template::Compile(std::string_view source) {
    auto compiled = std::make_shared<Compiled>();
    compiled->source = std::string(source);
    inja::Environment& environment = compiled->environment;
    // No file access. An include or extends names another template; with the
    // file search off, inja asks this callback for it, and the answer is a
    // refusal at compile -- not an empty template, and not a render-time
    // "not found" a rarely taken branch would hide.
    environment.set_search_included_templates_in_files(false);
    environment.set_include_callback(
        [](const std::filesystem::path&, const std::string&) -> inja::Template {
            throw IncludeRefused{};
        });
    // inja's line statements ("## for x in y" at a line's start) would make a
    // Markdown heading a statement. Set to the statement opener, which the
    // lexer matches first, so no line ever starts one.
    environment.set_line_statement("{%");
    // Values are text, not HTML.
    environment.set_html_autoescape(false);
    try {
        compiled->parsed = environment.parse(compiled->source);
    } catch (const IncludeRefused&) {
        throw TemplateError("include and extends are not supported: a template reads no other "
                            "template or file",
                            0, 0);
    } catch (const inja::InjaError& error) {
        throw TemplateError(error.message, error.location.line, error.location.column);
    } catch (const std::exception& error) {
        throw TemplateError(error.what(), 0, 0);
    }
    return Template(std::move(compiled));
}

std::string Template::Render(const nlohmann::json& data, std::size_t max_bytes) const {
    if (!compiled_) return {};
    CappedBuffer buffer(max_bytes);
    std::ostream out(&buffer);
    out.exceptions(std::ios::badbit);
    try {
        compiled_->environment.render_to(out, compiled_->parsed, data);
    } catch (const inja::InjaError& error) {
        throw TemplateError(error.message, error.location.line, error.location.column);
    } catch (const std::exception& error) {
        if (buffer.overflowed()) {
            throw TemplateError("the output exceeds " + std::to_string(max_bytes) + " bytes", 0,
                                0);
        }
        throw TemplateError(error.what(), 0, 0);
    }
    // A short write the stream did not throw for still stopped the output.
    if (buffer.overflowed()) {
        throw TemplateError("the output exceeds " + std::to_string(max_bytes) + " bytes", 0, 0);
    }
    return std::move(buffer.text());
}

const std::string& Template::source() const {
    static const std::string kEmpty;
    return compiled_ ? compiled_->source : kEmpty;
}

}  // namespace minimal::common
