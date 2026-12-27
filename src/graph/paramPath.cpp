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
    if (!text.empty() && text.front() == '/') {
        std::optional<ParamPath> path = parseParamPath(".." + text);
        if (!path || path->up != 1 || path->nodes.empty()) {
            return std::nullopt;
        }
        path->absolute = true;
        path->up = 0;
        return path;
    }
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

std::optional<ParamPath> parseNodePath(const std::string& text) {
    std::optional<ParamPath> path = parseParamPath(text + "/_");
    if (!path || path->nodes.empty()) {
        return std::nullopt;
    }
    path->param.clear();
    return path;
}

std::string paramPathText(const ParamPath& path) {
    std::string text = path.absolute ? "/" : "";
    for (int i = 0; i < path.up; ++i) {
        text += "../";
    }
    for (size_t i = 0; i < path.nodes.size(); ++i) {
        text += path.nodes[i];
        if (i + 1 < path.nodes.size() || !path.param.empty()) {
            text += "/";
        }
    }
    return text + path.param;
}

namespace {

constexpr const char* worldNames[] = {"worldx", "worldy", "worldrot", "worldscale"};

}  // namespace

const char* worldFunctionName(WorldValue value) { return worldNames[static_cast<int>(value)]; }

bool worldFunction(const std::string& name, WorldValue& value) {
    for (int i = 0; i < 4; ++i) {
        if (name == worldNames[i]) {
            value = static_cast<WorldValue>(i);
            return true;
        }
    }
    return false;
}

std::string worldSymbol(WorldValue value, const ParamPath& path) { return std::string(worldFunctionName(value)) + ":" + paramPathText(path); }

bool parseWorldSymbol(const std::string& symbol, WorldValue& value, ParamPath& path) {
    const size_t colon = symbol.find(':');
    if (colon == std::string::npos || !worldFunction(symbol.substr(0, colon), value)) {
        return false;
    }
    const std::optional<ParamPath> parsed = parseNodePath(symbol.substr(colon + 1));
    if (!parsed) {
        return false;
    }
    path = *parsed;
    return true;
}

std::string pathReference(const ParamPath& path, int depth) {
    const int up = path.absolute ? depth + 1 : path.up;
    if (up == 0) {
        return std::string();
    }
    std::string reference;
    for (int i = 1; i < up; ++i) {
        reference += "../";
    }
    return reference + (path.nodes.empty() ? std::string("parent") : path.nodes.front());
}

std::optional<ParamPath> pathOfSpan(const std::string& expression, const PathSpan& span) {
    const std::string text = expression.substr(span.begin, span.end - span.begin);
    return span.node ? parseNodePath(text) : parseParamPath(text);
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
        const std::string name = expression.substr(i, end - i);
        WorldValue world = WorldValue::x;
        const bool node = worldFunction(name, world) || name == nodePathFunction;
        i = end;
        if (name != "ch" && !node) {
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
        spans.push_back({at + 1, close, node});
        i = close + 1;
    }
    return spans;
}

}  // namespace jitnodes
