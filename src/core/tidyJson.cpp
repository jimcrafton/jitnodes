#include "jitnodes/core/tidyJson.h"

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string_view>

namespace jitnodes {

namespace {

bool isPlain(const json5::value& v) { return !v.is_array() && !v.is_object(); }

bool isIdentifier(std::string_view key) {
    if (key.empty() || std::isdigit(static_cast<unsigned char>(key[0]))) {
        return false;
    }
    for (char c : key) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
            return false;
        }
    }
    return true;
}

// A graph or geometry anywhere inside: a child graph, a "geometries" section, or a written geometry (its "prims") in "frozen" or "extra".
bool holdsBulk(const json5::value& v) {
    if (v.is_array()) {
        for (const json5::value& item : json5::array_view(v)) {
            if (!isPlain(item) && holdsBulk(item)) {
                return true;
            }
        }
        return false;
    }
    if (!v.is_object()) {
        return false;
    }
    for (auto [key, member] : json5::object_view(v)) {
        const std::string_view name(key);
        if (name == "graph" || name == "geometries" || name == "prims") {
            return true;
        }
    }
    for (auto [key, member] : json5::object_view(v)) {
        if (!isPlain(member) && holdsBulk(member)) {
            return true;
        }
    }
    return false;
}

bool isNodeRecord(const json5::value& v) {
    if (!v.is_object()) {
        return false;
    }
    bool typed = false;
    for (auto [key, member] : json5::object_view(v)) {
        typed = typed || (std::string_view(key) == "type" && member.is_string());
    }
    return typed && !holdsBulk(v);
}

class Writer {
public:
    explicit Writer(int width) : width_(static_cast<size_t>(width)) {}

    std::string& text() { return out_; }

    // v at the current position, which is `column` columns into a line that starts with `indent` spaces.
    void block(const json5::value& v, size_t indent, size_t column) {
        if (isPlain(v)) {
            plain(v);
            return;
        }
        const size_t mark = out_.size();
        // One column is kept for the comma that may follow.
        if (isNodeRecord(v) ? flat(v, SIZE_MAX) : flat(v, mark + (column + 1 < width_ ? width_ - column - 1 : 0))) {
            return;
        }
        out_.resize(mark);
        if (v.is_object()) {
            out_ += "{\n";
            const json5::object_view members(v);
            size_t left = members.size();
            for (auto [key, member] : members) {
                spaces(indent + 2);
                const size_t start = out_.size() - (indent + 2);
                writeKey(key);
                out_ += ": ";
                block(member, indent + 2, out_.size() - start);
                if (--left > 0) {
                    out_ += ',';
                }
                out_ += '\n';
            }
            spaces(indent);
            out_ += '}';
            return;
        }
        const json5::array_view items(v);
        bool allPlain = true;
        for (const json5::value& item : items) {
            allPlain = allPlain && isPlain(item);
        }
        out_ += "[\n";
        if (allPlain) {
            packed(items, indent + 2);
        } else {
            for (size_t i = 0; i < items.size(); ++i) {
                spaces(indent + 2);
                block(items[i], indent + 2, indent + 2);
                if (i + 1 < items.size()) {
                    out_ += ',';
                }
                out_ += '\n';
            }
        }
        spaces(indent);
        out_ += ']';
    }

private:
    // As many values to a line as fit; one that does not fit on a line of its own still gets one.
    void packed(const json5::array_view& items, size_t indent) {
        size_t lineStart = out_.size();
        spaces(indent);
        bool first = true;
        for (size_t i = 0; i < items.size(); ++i) {
            const size_t before = out_.size();
            if (!first) {
                out_ += ' ';
            }
            plain(items[i]);
            if (i + 1 < items.size()) {
                out_ += ',';
            }
            if (!first && out_.size() - lineStart > width_) {
                std::string value = out_.substr(before + 1);
                out_.resize(before);
                out_ += '\n';
                lineStart = out_.size();
                spaces(indent);
                out_ += value;
            }
            first = false;
        }
        out_ += '\n';
    }

    // The one-line form of v; false once the text would pass `limit` (a size of out_), leaving what it wrote.
    bool flat(const json5::value& v, size_t limit) {
        if (isPlain(v)) {
            plain(v);
            return out_.size() <= limit;
        }
        if (v.is_object()) {
            const json5::object_view members(v);
            if (members.empty()) {
                out_ += "{}";
                return out_.size() <= limit;
            }
            out_ += "{ ";
            bool first = true;
            for (auto [key, member] : members) {
                if (!first) {
                    out_ += ", ";
                }
                first = false;
                writeKey(key);
                out_ += ": ";
                if (!flat(member, limit)) {
                    return false;
                }
            }
            out_ += " }";
            return out_.size() <= limit;
        }
        const json5::array_view items(v);
        out_ += '[';
        for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0) {
                out_ += ", ";
            }
            if (!flat(items[i], limit)) {
                return false;
            }
        }
        out_ += ']';
        return out_.size() <= limit;
    }

    void plain(const json5::value& v) {
        if (v.is_null()) {
            out_ += "null";
        } else if (v.is_boolean()) {
            out_ += v.get_bool() ? "true" : "false";
        } else if (v.is_number()) {
            number(v.get<double>());
        } else {
            quoted(v.get_c_str());
        }
    }

    // As json5's writer with the stream at 9 significant digits: a whole number as an integer, anything else as %g.
    void number(double d) {
        char buffer[40];
        double whole = 0.0;
        if (std::modf(d, &whole) == 0.0 && std::fabs(d) < 9.2e18) {
            std::snprintf(buffer, sizeof buffer, "%lld", static_cast<long long>(d));
        } else {
            std::snprintf(buffer, sizeof buffer, "%.9g", d);
        }
        out_ += buffer;
    }

    void quoted(const char* s) {
        out_ += '"';
        for (; *s != '\0'; ++s) {
            switch (*s) {
                case '\n': out_ += "\\n"; break;
                case '\r': out_ += "\\r"; break;
                case '\t': out_ += "\\t"; break;
                case '"': out_ += "\\\""; break;
                case '\\': out_ += "\\\\"; break;
                default: out_ += *s; break;
            }
        }
        out_ += '"';
    }

    void writeKey(std::string_view key) {
        if (isIdentifier(key)) {
            out_ += key;
        } else {
            quoted(std::string(key).c_str());
        }
    }

    void spaces(size_t n) { out_.append(n, ' '); }

    size_t width_;
    std::string out_;
};

}  // namespace

std::string tidyJson5(const json5::value& v, int width, bool trailingNewline) {
    Writer writer(width);
    writer.block(v, 0, 0);
    if (trailingNewline) {
        writer.text() += '\n';
    }
    return std::move(writer.text());
}

}  // namespace jitnodes
