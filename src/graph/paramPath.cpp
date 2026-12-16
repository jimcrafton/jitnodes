#include "jitnodes/graph/paramPath.h"

#include <cctype>

namespace jitnodes {

namespace {

bool identifierChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

bool isName(const std::string& part) {
    if (part.empty() || std::isdigit(static_cast<unsigned char>(part[0]))) {
        return false;
    }
    for (char c : part) {
        if (!identifierChar(c)) {
            return false;
        }
    }
    return true;
}

// A parameter name may hold component dots (`N.x`).
bool isParamName(const std::string& part) {
    if (part.empty() || part.front() == '.' || part.back() == '.') {
        return false;
    }
    size_t start = 0;
    while (start <= part.size()) {
        size_t dot = part.find('.', start);
        if (dot == std::string::npos) {
            dot = part.size();
        }
        if (!isName(part.substr(start, dot - start))) {
            return false;
        }
        start = dot + 1;
    }
    return true;
}

}  // namespace

std::optional<ParamPath> parseParamPath(const std::string& text) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;) {
        const size_t slash = text.find('/', start);
        parts.push_back(text.substr(start, slash == std::string::npos ? std::string::npos : slash - start));
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    ParamPath path;
    path.param = parts.back();
    parts.pop_back();
    if (!isParamName(path.param)) {
        return std::nullopt;
    }
    for (const std::string& part : parts) {
        if (part == "..") {
            if (!path.nodes.empty()) {
                return std::nullopt;
            }
            ++path.up;
        } else if (isName(part)) {
            path.nodes.push_back(part);
        } else {
            return std::nullopt;
        }
    }
    if (path.up == 0 && !path.nodes.empty()) {
        return std::nullopt;
    }
    return path;
}

std::string paramPathText(const ParamPath& path) {
    std::string text;
    for (int i = 0; i < path.up; ++i) {
        text += "../";
    }
    for (const std::string& name : path.nodes) {
        text += name + "/";
    }
    return text + path.param;
}

std::string pathReference(const ParamPath& path) {
    if (path.up == 0) {
        return std::string();
    }
    std::string reference;
    for (int i = 1; i < path.up; ++i) {
        reference += "../";
    }
    return reference + (path.nodes.empty() ? std::string("parent") : path.nodes.front());
}

std::vector<PathSpan> pathSpansIn(const std::string& expression) {
    std::vector<PathSpan> spans;
    size_t i = 0;
    while (i < expression.size()) {
        const char c = expression[i];
        if (c == '"') {
            ++i;
            while (i < expression.size() && expression[i] != '"') {
                ++i;
            }
            ++i;
            continue;
        }
        if (!identifierChar(c)) {
            ++i;
            continue;
        }
        size_t end = i;
        while (end < expression.size() && (identifierChar(expression[end]) || expression[end] == '.')) {
            ++end;
        }
        const bool call = expression.compare(i, end - i, "ch") == 0;
        i = end;
        if (!call) {
            continue;
        }
        size_t at = end;
        while (at < expression.size() && std::isspace(static_cast<unsigned char>(expression[at]))) {
            ++at;
        }
        if (at >= expression.size() || expression[at] != '(') {
            continue;
        }
        ++at;
        while (at < expression.size() && std::isspace(static_cast<unsigned char>(expression[at]))) {
            ++at;
        }
        if (at >= expression.size() || expression[at] != '"') {
            continue;
        }
        const size_t close = expression.find('"', at + 1);
        if (close == std::string::npos) {
            break;
        }
        spans.push_back({at + 1, close});
        i = close + 1;
    }
    return spans;
}

}  // namespace jitnodes
