#include "jitnodes/graph/pathLinks.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <set>

#include "jitnodes/graph/network.h"

namespace jitnodes {

namespace {

bool identifierChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

std::string chainText(const NodeChain& chain) {
    std::string text;
    for (const std::string& name : chain) {
        text += "/" + name;
    }
    return text;
}

// The paths of a node's expressions in the order PathLink::index counts them; nullopt for a literal that is not a path.
std::vector<std::optional<ParamPath>> pathsOfNode(const Node& node, std::vector<std::string>* texts = nullptr) {
    std::vector<std::optional<ParamPath>> paths;
    node.forEachExpression([&](const std::string& expression) {
        for (const PathSpan& span : pathSpansIn(expression)) {
            paths.push_back(pathOfSpan(expression, span));
            if (texts != nullptr) {
                texts->push_back(expression.substr(span.begin, span.end - span.begin));
            }
        }
    });
    return paths;
}

void collectLinks(const Network& net, NodeId id, const NodeChain& as, std::vector<PathLink>& links) {
    const Node& node = net.node(id);
    std::vector<std::string> texts;
    const std::vector<std::optional<ParamPath>> paths = pathsOfNode(node, &texts);
    for (size_t i = 0; i < paths.size(); ++i) {
        if (!paths[i]) {
            continue;
        }
        PathLink link;
        link.reader = as;
        link.index = i;
        link.param = paths[i]->param;
        link.absolute = paths[i]->absolute;
        link.text = texts[i];
        if (const std::optional<NodeChain> target = pathChain(as, *paths[i])) {
            link.target = *target;
        }
        links.push_back(std::move(link));
    }
    const Network* child = node.isAssetInstance() ? nullptr : node.childNetwork();
    if (child != nullptr) {
        for (const NodeId inner : child->nodeIds()) {
            NodeChain innerChain = as;
            innerChain.push_back(child->node(inner).name());
            collectLinks(*child, inner, innerChain, links);
        }
    }
}

}  // namespace

NodeChain nodeChain(const Network& net, NodeId id) {
    NodeChain chain;
    const Network* at = &net;
    while (at != nullptr && id != invalidNodeId) {
        chain.push_back(at->node(id).name());
        id = at->ownerNode();
        at = at->parent();
    }
    std::reverse(chain.begin(), chain.end());
    return chain;
}

std::pair<Network*, NodeId> findChain(Network& root, const NodeChain& chain) {
    Network* net = &root;
    NodeId at = invalidNodeId;
    for (const std::string& name : chain) {
        Network* inside = at == invalidNodeId ? net : (net->node(at).isAssetInstance() ? nullptr : net->node(at).childNetwork());
        if (inside == nullptr) {
            return {nullptr, invalidNodeId};
        }
        const NodeId next = inside->findNode(name);
        if (next == invalidNodeId) {
            return {nullptr, invalidNodeId};
        }
        net = inside;
        at = next;
    }
    if (at == invalidNodeId) {
        return {nullptr, invalidNodeId};
    }
    return {net, at};
}

std::optional<NodeChain> pathChain(const NodeChain& reader, const ParamPath& path) {
    if (path.absolute) {
        return path.nodes;
    }
    if (path.up == 0) {
        return reader;
    }
    const int n = static_cast<int>(reader.size());
    if (path.up > n) {
        return std::nullopt;
    }
    NodeChain target(reader.begin(), reader.begin() + (n - path.up));
    target.insert(target.end(), path.nodes.begin(), path.nodes.end());
    if (target.empty()) {
        return std::nullopt;
    }
    return target;
}

ParamPath pathBetween(const NodeChain& reader, const NodeChain& target, const std::string& param, bool absolute) {
    ParamPath path;
    path.param = param;
    if (absolute) {
        path.absolute = true;
        path.nodes = target;
        return path;
    }
    if (target == reader && !param.empty()) {
        return path;
    }
    const size_t n = reader.size();
    size_t common = 0;
    while (common + 1 < n && common < target.size() && reader[common] == target[common]) {
        ++common;
    }
    if (common == target.size() && param.empty()) {
        --common;   // a node path names its node
    }
    path.up = static_cast<int>(n - common);
    path.nodes.assign(target.begin() + static_cast<std::ptrdiff_t>(common), target.end());
    return path;
}

std::vector<PathLink> pathLinksOf(const Network& net, NodeId id, const NodeChain& as) {
    std::vector<PathLink> links;
    collectLinks(net, id, as, links);
    return links;
}

static bool hasChain(const Network& root, const NodeChain& chain) {
    const Network* net = &root;
    for (size_t i = 0; i < chain.size(); ++i) {
        const NodeId at = net == nullptr ? invalidNodeId : net->findNode(chain[i]);
        if (at == invalidNodeId) {
            return false;
        }
        net = net->node(at).childNetwork();
    }
    return !chain.empty();
}

std::vector<PathLink> allPathLinks(const Network& root) {
    std::vector<PathLink> links;
    for (const NodeId id : root.nodeIds()) {
        collectLinks(root, id, NodeChain{root.node(id).name()}, links);
    }
    for (PathLink& link : links) {
        if (!link.target.empty() && !hasChain(root, link.target)) {
            link.target.clear();
        }
    }
    return links;
}

NodeChain movedChain(const NodeChain& chain, const ChainMoves& moves) {
    for (size_t length = chain.size(); length > 0; --length) {
        const auto it = moves.find(NodeChain(chain.begin(), chain.begin() + static_cast<std::ptrdiff_t>(length)));
        if (it != moves.end()) {
            NodeChain moved = it->second;
            moved.insert(moved.end(), chain.begin() + static_cast<std::ptrdiff_t>(length), chain.end());
            return moved;
        }
    }
    return chain;
}

Relinked relinkPaths(Network& root, const std::vector<PathLink>& links, const ChainMoves& moves) {
    Relinked result;
    // reader's new chain -> (index -> new path text)
    std::map<NodeChain, std::map<size_t, std::string>> rewrites;
    std::map<NodeChain, std::vector<std::optional<ParamPath>>> current;
    for (const PathLink& link : links) {
        if (link.target.empty()) {
            continue;
        }
        const NodeChain reader = movedChain(link.reader, moves);
        const std::pair<Network*, NodeId> readerNode = findChain(root, reader);
        if (readerNode.first == nullptr) {
            continue;
        }
        const NodeChain target = movedChain(link.target, moves);
        if (findChain(root, target).first == nullptr) {
            result.lost.push_back(reader.back() + " reads " + link.text + ", which is gone");
            continue;
        }
        auto paths = current.find(reader);
        if (paths == current.end()) {
            paths = current.emplace(reader, pathsOfNode(readerNode.first->node(readerNode.second))).first;
        }
        if (link.index >= paths->second.size()) {
            continue;
        }
        const std::optional<ParamPath>& now = paths->second[link.index];
        if (now && now->param == link.param && pathChain(reader, *now) == target) {
            continue;
        }
        const std::string text = paramPathText(pathBetween(reader, target, link.param, link.absolute));
        rewrites[reader][link.index] = text;
        result.changed.push_back(chainText(reader) + ": " + link.text + " -> " + text);
    }
    if (!result.lost.empty()) {
        result.changed.clear();
        return result;
    }
    for (const auto& [reader, texts] : rewrites) {
        const std::pair<Network*, NodeId> found = findChain(root, reader);
        size_t index = 0;
        found.first->node(found.second).rewriteExpressions([&](const std::string& expression) {
            std::string out = expression;
            const std::vector<PathSpan> spans = pathSpansIn(expression);
            const size_t first = index;
            index += spans.size();
            for (size_t s = spans.size(); s-- > 0;) {
                const auto it = texts.find(first + s);
                if (it != texts.end()) {
                    out.replace(spans[s].begin, spans[s].end - spans[s].begin, it->second);
                }
            }
            return out;
        });
    }
    return result;
}

size_t referencesToPaths(Network& net, NodeId id, const std::vector<std::string>& names) {
    const std::set<std::string> wanted(names.begin(), names.end());
    size_t count = 0;
    net.node(id).rewriteExpressions([&](const std::string& text) {
        std::string out;
        size_t i = 0;
        while (i < text.size()) {
            const char c = text[i];
            if (std::isdigit(static_cast<unsigned char>(c)) || c == '.') {
                while (i < text.size() && (identifierChar(text[i]) || text[i] == '.')) {
                    out += text[i++];
                }
            } else if (c == '"') {
                const size_t close = text.find('"', i + 1);
                const size_t end = close == std::string::npos ? text.size() : close + 1;
                out += text.substr(i, end - i);
                i = end;
            } else if (identifierChar(c)) {
                size_t end = i;
                while (end < text.size() && identifierChar(text[end])) {
                    ++end;
                }
                const std::string word = text.substr(i, end - i);
                if (wanted.count(word) != 0 && end + 1 < text.size() && text[end] == '.' && identifierChar(text[end + 1])) {
                    size_t paramEnd = end + 1;
                    while (paramEnd < text.size() && (identifierChar(text[paramEnd]) || text[paramEnd] == '.')) {
                        ++paramEnd;
                    }
                    const std::string param = text.substr(end + 1, paramEnd - end - 1);
                    out += word == "parent" ? "ch(\"../" + param + "\")" : "ch(\"../" + word + "/" + param + "\")";
                    ++count;
                    i = paramEnd;
                } else {
                    out += word;
                    i = end;
                }
            } else {
                out += text[i++];
            }
        }
        return out;
    });
    return count;
}

}  // namespace jitnodes
