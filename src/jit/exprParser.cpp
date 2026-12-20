#include "jitnodes/jit/exprParser.h"

#include <cctype>
#include <cstdlib>
#include <map>
#include <optional>
#include <stdexcept>

#include "jitnodes/core/stackGuard.h"
#include "jitnodes/graph/paramPath.h"
#include "jitnodes/graph/ramp.h"

namespace jitnodes {

namespace {

class Parser {
public:
    Parser(const std::string& src, const std::vector<std::string>& paramNames, const std::map<std::string, float>& constants,
           std::vector<WrangleParam>* declared)
        : src_(src), paramNames_(paramNames), constants_(constants), declared_(declared) {
        spec_.paramCount = static_cast<int>(paramNames.size());
        if (declared_ != nullptr) {
            declared_->clear();
        }
    }

    KernelSpec run() {
        skipSpace();
        while (pos_ < src_.size()) {
            if (declared_ != nullptr && src_[pos_] == '|') {
                if (assigned_) {
                    fail("declarations must come before the first assignment");
                }
                declarations();
                skipSpace();
                continue;
            }
            assigned_ = true;
            std::string name = identifier();
            if (name.empty()) fail("expected assignment target");
            for (const auto& p : paramNames_)
                if (p == name) fail("cannot assign to parameter '" + name + "'");
            if (declaredSlots_.count(name) != 0 || rampSlots_.count(name) != 0) {
                fail("cannot assign to parameter '" + name + "'");
            }
            expect('=');
            int value = asValue(expr());
            expect(';');
            if (isLocal(name)) {
                locals_[name] = value;
                skipSpace();
                continue;
            }
            int channel = spec_.channelIndex(name);
            current_[channel] = value;
            skipSpace();
        }
        for (const auto& [channel, node] : current_) spec_.stores.emplace_back(channel, node);
        return std::move(spec_);
    }

private:
    [[noreturn]] void fail(const std::string& msg) const {
        throw std::runtime_error("wrangle parse error at offset " + std::to_string(pos_) + ": " + msg);
    }

    bool peekIs(char c) {
        skipSpace();
        return pos_ < src_.size() && src_[pos_] == c;
    }

    float signedNumber() {
        skipSpace();
        const bool negative = accept("-");
        skipSpace();
        char* end = nullptr;
        const char* start = src_.c_str() + pos_;
        if (pos_ >= src_.size() || !(std::isdigit(static_cast<unsigned char>(*start)) || *start == '.')) {
            fail("expected a number");
        }
        const float v = std::strtof(start, &end);
        if (end == start) {
            fail("bad number");
        }
        pos_ = static_cast<size_t>(end - src_.c_str());
        return negative ? -v : v;
    }

    // `| name [= value] [(min, max)], ... |`: pos_ is on the opening bar.
    void declarations() {
        ++pos_;
        do {
            declaration();
        } while (accept(","));
        expect('|');
    }

    // One item of a list: `gain`, `gain = 1.5`, `radius = 2(0, 10)`, `count(1,)`, `ratio(,1)`. A bound left empty is not set.
    void declaration() {
        const std::string name = identifier();
        if (name.empty()) {
            fail("expected a parameter name");
        }
        static const char* const reserved[] = {"code", "class", "time", "frame", "pi", "parent", "sampleIndex"};
        bool taken = declaredSlots_.count(name) != 0 || rampSlots_.count(name) != 0 || constants_.count(name) != 0 || isLocal(name) || name.find('.') != std::string::npos ||
                     name.compare(0, 2, "__") == 0;
        for (const auto& p : paramNames_) {
            taken = taken || p == name;
        }
        for (const char* r : reserved) {
            taken = taken || name == r;
        }
        if (taken) {
            fail("cannot declare parameter '" + name + "'");
        }
        WrangleParam param;
        param.name = name;
        if (accept("=")) {
            if (acceptRamp()) {
                rampDeclaration(param);
                return;
            }
            param.value = signedNumber();
        }
        if (accept("(")) {
            if (!peekIs(',')) {
                param.minimum = signedNumber();
                param.hasMinimum = true;
            }
            expect(',');
            if (!peekIs(')')) {
                param.maximum = signedNumber();
                param.hasMaximum = true;
            }
            expect(')');
            if (param.hasMinimum && param.hasMaximum && param.minimum > param.maximum) {
                fail("the limits of '" + name + "' have the minimum above the maximum");
            }
        }
        param.slot = spec_.paramCount++;
        declaredSlots_[name] = param.slot;
        declared_->push_back(param);
    }

    // Takes `ramp(`, leaving anything else where it is.
    bool acceptRamp() {
        skipSpace();
        const size_t start = pos_;
        if (identifier() == "ramp" && accept("(")) {
            return true;
        }
        pos_ = start;
        return false;
    }

    // The rest of `name = ramp("...")`.
    void rampDeclaration(WrangleParam& param) {
        static const char* const functions[] = {"min",   "max",   "abs",  "sqrt", "sin",     "cos",     "exp",       "log",  "floor",
                                                "ceil",  "pow",   "clamp", "lerp", "tan",     "asin",    "acos",      "atan", "atan2",
                                                "radians", "degrees", "fmod", "fract", "smoothstep", "fit", "hsv", "hsl"};
        for (const char* function : functions) {
            if (param.name == function) {
                fail("cannot declare ramp '" + param.name + "', a function has that name");
            }
        }
        param.ramp = true;
        param.rampDefault = atStringLiteral() ? stringLiteral() : Ramp().toText();
        expect(')');
        if (Ramp::parentReference(param.rampDefault).empty()) {
            const std::string problem = Ramp::check(param.rampDefault);
            if (!problem.empty()) {
                fail("ramp '" + param.name + "': " + problem);
            }
        }
        param.slot = spec_.paramCount;
        spec_.paramCount += WrangleParam::rampSlots;
        rampSlots_[param.name] = param.slot;
        declared_->push_back(param);
    }

    // The value of a declared ramp at `x`: linear between the two table entries around it. The comparisons are written so that a NaN
    // ends up at the start of the table, never outside it.
    int rampCall(int slot, int x) {
        ExprGraph& g = spec_.graph;
        const int zero = g.constant(0.0f);
        const int last = g.constant(static_cast<float>(WrangleParam::rampSamples - 1));
        int t = g.binary(Op::mul, g.binary(Op::sub, x, g.param(slot)), g.param(slot + 1));
        t = g.select(g.binary(Op::gt, t, zero), t, zero);
        t = g.select(g.binary(Op::lt, t, last), t, last);
        const int low = g.unary(Op::floor, t);
        const int next = g.binary(Op::add, low, g.constant(1.0f));
        const int high = g.select(g.binary(Op::lt, next, last), next, last);
        const int from = g.gather(slot + 2, low);
        const int to = g.gather(slot + 2, high);
        return g.binary(Op::add, from, g.binary(Op::mul, g.binary(Op::sub, to, from), g.binary(Op::sub, t, low)));
    }

    // '__' is reserved (the scalar-expression wrapper stores to `__result`).
    static bool isLocal(const std::string& name) { return name.size() > 1 && name[0] == '_' && name[1] != '_'; }

    // A '#' starts a comment that runs to the end of the line; strings never reach here, so a '#' inside one is text.
    void skipSpace() {
        for (;;) {
            while (pos_ < src_.size() && std::isspace(static_cast<unsigned char>(src_[pos_]))) {
                ++pos_;
            }
            if (pos_ >= src_.size() || src_[pos_] != '#') {
                return;
            }
            while (pos_ < src_.size() && src_[pos_] != '\n') {
                ++pos_;
            }
        }
    }

    bool accept(const char* tok) {
        skipSpace();
        size_t n = std::char_traits<char>::length(tok);
        if (src_.compare(pos_, n, tok) != 0) return false;
        pos_ += n;
        return true;
    }

    // Like accept, but refuses to consume a prefix of a longer operator (e.g. '<' of '<=').
    bool acceptOp(const char* tok, const char* notFollowedBy = "") {
        skipSpace();
        size_t n = std::char_traits<char>::length(tok);
        if (src_.compare(pos_, n, tok) != 0) return false;
        if (pos_ + n < src_.size()) {
            for (const char* p = notFollowedBy; *p; ++p)
                if (src_[pos_ + n] == *p) return false;
        }
        pos_ += n;
        return true;
    }

    void expect(char c) {
        skipSpace();
        if (pos_ >= src_.size() || src_[pos_] != c) fail(std::string("expected '") + c + "'");
        ++pos_;
    }

    std::string identifier() {
        skipSpace();
        size_t start = pos_;
        if (pos_ < src_.size() && (std::isalpha(static_cast<unsigned char>(src_[pos_])) || src_[pos_] == '_')) {
            while (pos_ < src_.size() && (std::isalnum(static_cast<unsigned char>(src_[pos_])) || src_[pos_] == '_' || isComponentDot())) ++pos_;
        }
        return src_.substr(start, pos_ - start);
    }

    int asValue(int node) {
        switch (spec_.graph.nodes()[static_cast<size_t>(node)].op) {
            case Op::lt: case Op::gt: case Op::le: case Op::ge: case Op::eq:
            case Op::logicalAnd: case Op::logicalOr: case Op::logicalNot:
                return spec_.graph.select(node, spec_.graph.constant(1.0f), spec_.graph.constant(0.0f));
            default: return node;
        }
    }

    bool isComponentDot() const {
        return src_[pos_] == '.' && pos_ + 1 < src_.size() && std::isalpha(static_cast<unsigned char>(src_[pos_ + 1]));
    }

    int expr() {
        DepthGuard guard(*this);
        return ternary();
    }

    // Conditions must be real masks (all ones / all zeros) so every instruction set can blend with them;
    // any other value is truthy when it is not zero (NaN counts as true), as in C.
    int asMask(int node) {
        switch (spec_.graph.nodes()[static_cast<size_t>(node)].op) {
            case Op::lt: case Op::gt: case Op::le: case Op::ge: case Op::eq:
            case Op::logicalAnd: case Op::logicalOr: case Op::logicalNot:
                return node;
            default:
                return spec_.graph.unary(Op::logicalNot, spec_.graph.binary(Op::eq, node, spec_.graph.constant(0.0f)));
        }
    }

    int ternary() {
        int cond = logicalOr();
        if (accept("?")) {
            cond = asMask(cond);
            int a = expr();
            expect(':');
            int b = expr();
            return spec_.graph.select(cond, a, b);
        }
        return cond;
    }

    int logicalOr() {
        int l = logicalAnd();
        while (accept("||")) l = spec_.graph.binary(Op::logicalOr, asMask(l), asMask(logicalAnd()));
        return l;
    }

    int logicalAnd() {
        int l = comparison();
        while (accept("&&")) l = spec_.graph.binary(Op::logicalAnd, asMask(l), asMask(comparison()));
        return l;
    }

    bool atStringLiteral() {
        skipSpace();
        return pos_ < src_.size() && src_[pos_] == '"';
    }

    std::string stringLiteral() {
        ++pos_;
        std::string text;
        for (;; ++pos_) {
            if (pos_ >= src_.size() || src_[pos_] == '\n') fail("unterminated string");
            char c = src_[pos_];
            if (c == '"') break;
            if (c == '\\' && pos_ + 1 < src_.size() && (src_[pos_ + 1] == '"' || src_[pos_ + 1] == '\\')) c = src_[++pos_];
            text += c;
        }
        ++pos_;
        return text;
    }

    // `attribute == "text"` compares ids: the literal becomes a parameter that holds its id in the attribute's table (see KernelSpec::StringParam).
    int stringComparison(int attribute, const std::string& text, bool equal) {
        ExprGraph& g = spec_.graph;
        const ExprNode& n = g.nodes()[static_cast<size_t>(attribute)];
        if (n.op != Op::load) fail("a string can only be compared with an attribute");
        int param = -1;
        for (const KernelSpec::StringParam& sp : spec_.stringParams)
            if (sp.channel == n.index && sp.text == text) param = sp.paramIndex;
        if (param < 0) {
            param = spec_.paramCount++;
            spec_.stringParams.push_back({param, n.index, text});
        }
        const int same = g.binary(Op::eq, attribute, g.param(param));
        return equal ? same : g.unary(Op::logicalNot, same);
    }

    int comparison() {
        ExprGraph& g = spec_.graph;
        if (atStringLiteral()) {
            const std::string text = stringLiteral();
            const bool equal = accept("==");
            if (!equal && !accept("!=")) fail("a string can only be compared with == or !=");
            return stringComparison(additive(), text, equal);
        }
        int l = additive();
        if (accept("==")) {
            if (atStringLiteral()) return stringComparison(l, stringLiteral(), true);
            return g.binary(Op::eq, l, additive());
        }
        if (accept("!=")) {
            if (atStringLiteral()) return stringComparison(l, stringLiteral(), false);
            return g.unary(Op::logicalNot, g.binary(Op::eq, l, additive()));
        }
        if (accept("<=")) return g.binary(Op::le, l, additive());
        if (accept(">=")) return g.binary(Op::ge, l, additive());
        if (accept("<")) return g.binary(Op::lt, l, additive());
        if (accept(">")) return g.binary(Op::gt, l, additive());
        return l;
    }

    int additive() {
        int l = multiplicative();
        for (;;) {
            if (accept("+")) l = spec_.graph.binary(Op::add, l, multiplicative());
            else if (accept("-")) l = spec_.graph.binary(Op::sub, l, multiplicative());
            else return l;
        }
    }

    int multiplicative() {
        int l = unaryExpr();
        for (;;) {
            if (accept("*")) {
                l = spec_.graph.binary(Op::mul, l, unaryExpr());
            } else if (accept("/")) {
                l = spec_.graph.binary(Op::div, l, unaryExpr());
            } else if (accept("%")) {
                l = fmodOf(l, unaryExpr());
            } else {
                return l;
            }
        }
    }

    int unaryExpr() {
        DepthGuard guard(*this);
        if (accept("-")) return spec_.graph.unary(Op::neg, unaryExpr());
        if (acceptOp("!", "=")) return spec_.graph.unary(Op::logicalNot, asMask(unaryExpr()));
        return primary();
    }

    int primary() {
        skipSpace();
        if (pos_ >= src_.size()) fail("unexpected end of input");
        char c = src_[pos_];
        if (c == '"') fail("a string can only be compared with an attribute using == or !=");
        if (c == '(') {
            ++pos_;
            int v = expr();
            expect(')');
            return v;
        }
        if (std::isdigit(static_cast<unsigned char>(c)) || c == '.') {
            char* end = nullptr;
            float v = std::strtof(src_.c_str() + pos_, &end);
            if (end == src_.c_str() + pos_) fail("bad number");
            pos_ = static_cast<size_t>(end - src_.c_str());
            return spec_.graph.constant(v);
        }
        std::string name = identifier();
        if (name.empty()) fail(std::string("unexpected character '") + c + "'");
        if (name == "ch" && declared_ == nullptr && accept("(")) {
            return channelPath();
        }
        WorldValue world = WorldValue::x;
        if (declared_ == nullptr && worldFunction(name, world) && accept("(")) {
            return worldPath(world);
        }
        if (accept("(")) return call(name);
        for (size_t i = 0; i < paramNames_.size(); ++i)
            if (paramNames_[i] == name) return spec_.graph.param(static_cast<int>(i));
        const auto declaredSlot = declaredSlots_.find(name);
        if (declaredSlot != declaredSlots_.end()) {
            return spec_.graph.param(declaredSlot->second);
        }
        if (rampSlots_.count(name) != 0) {
            fail("'" + name + "' is a ramp; read it as " + name + "(x)");
        }
        const auto constant = constants_.find(name);
        if (constant != constants_.end()) return spec_.graph.constant(constant->second);
        if (name == "sampleIndex") return spec_.graph.index();
        if (isLocal(name)) {
            const auto local = locals_.find(name);
            if (local == locals_.end()) fail("'" + name + "' is read before it is assigned");
            return local->second;
        }
        int channel = spec_.channelIndex(name);
        auto it = current_.find(channel);
        return it != current_.end() ? it->second : spec_.graph.load(channel);
    }

    // The rest of `ch("path")`: the path, or the parameter's own name when it has no '/', becomes the symbol the expression reads.
    int channelPath() {
        if (!atStringLiteral()) {
            fail("ch() takes a parameter path in quotes, such as ch(\"../circle2/radius\")");
        }
        const std::string text = stringLiteral();
        expect(')');
        const std::optional<ParamPath> path = parseParamPath(text);
        if (!path) {
            fail("'" + text + "' is not a parameter path; write ../node/param, ../param, param or /layer/node/param");
        }
        static const char* const reserved[] = {"time", "frame", "pi"};
        for (const char* r : reserved) {
            if (!path->absolute && path->up == 0 && path->param == r) {
                fail("'" + text + "' is not a parameter; read " + r + " by its name");
            }
        }
        const int channel = spec_.channelIndex(paramPathText(*path));
        return spec_.graph.load(channel);
    }

    // The rest of `worldx("path")` and the other page-position functions: a node path, read through a symbol worldSymbol makes.
    int worldPath(WorldValue world) {
        const std::string fn = worldFunctionName(world);
        if (!atStringLiteral()) {
            fail(fn + "() takes a node path in quotes, such as " + fn + "(\"../circle2\") or " + fn + "(\"/Layer1/circle2\")");
        }
        const std::string text = stringLiteral();
        expect(')');
        const std::optional<ParamPath> path = parseNodePath(text);
        if (!path) {
            fail("'" + text + "' is not a node path; write ../node or /layer/node");
        }
        const int channel = spec_.channelIndex(worldSymbol(world, *path));
        return spec_.graph.load(channel);
    }

    int call(const std::string& fn) {
        std::vector<int> args;
        if (!accept(")")) {
            do args.push_back(expr());
            while (accept(","));
            expect(')');
        }
        ExprGraph& g = spec_.graph;
        auto need = [&](size_t n) {
            if (args.size() != n) fail(fn + "() expects " + std::to_string(n) + " argument(s)");
        };
        const auto ramp = rampSlots_.find(fn);
        if (ramp != rampSlots_.end()) {
            need(1);
            return rampCall(ramp->second, asValue(args[0]));
        }
        if (fn == "min") { need(2); return g.binary(Op::min, args[0], args[1]); }
        if (fn == "max") { need(2); return g.binary(Op::max, args[0], args[1]); }
        if (fn == "abs") { need(1); return g.unary(Op::abs, args[0]); }
        if (fn == "sqrt") { need(1); return g.unary(Op::sqrt, args[0]); }
        if (fn == "sin") { need(1); return g.unary(Op::sin, args[0]); }
        if (fn == "cos") { need(1); return g.unary(Op::cos, args[0]); }
        if (fn == "exp") { need(1); return g.unary(Op::exp, args[0]); }
        if (fn == "log") { need(1); return g.unary(Op::log, args[0]); }
        if (fn == "floor") { need(1); return g.unary(Op::floor, args[0]); }
        if (fn == "ceil") { need(1); return g.unary(Op::ceil, args[0]); }
        if (fn == "pow") { need(2); return g.binary(Op::pow, args[0], args[1]); }
        if (fn == "clamp") { need(3); return g.binary(Op::min, g.binary(Op::max, args[0], args[1]), args[2]); }
        if (fn == "lerp") {
            need(3);
            return g.binary(Op::add, args[0], g.binary(Op::mul, g.binary(Op::sub, args[1], args[0]), args[2]));
        }
        if (fn == "tan") {
            need(1);
            return g.binary(Op::div, g.unary(Op::sin, args[0]), g.unary(Op::cos, args[0]));
        }
        if (fn == "atan") {
            need(1);
            return g.unary(Op::atan, args[0]);
        }
        if (fn == "atan2") {
            need(2);
            return atan2Of(args[0], args[1]);
        }
        if (fn == "asin" || fn == "acos") {
            need(1);
            const int x = args[0];
            const int other = g.unary(Op::sqrt, g.binary(Op::sub, g.constant(1.0f), g.binary(Op::mul, x, x)));
            return fn == "asin" ? atan2Of(x, other) : atan2Of(other, x);
        }
        if (fn == "radians") {
            need(1);
            return g.binary(Op::mul, args[0], g.constant(kPi / 180.0f));
        }
        if (fn == "degrees") {
            need(1);
            return g.binary(Op::mul, args[0], g.constant(180.0f / kPi));
        }
        if (fn == "fmod") {
            need(2);
            return fmodOf(args[0], args[1]);
        }
        if (fn == "fract") {
            need(1);
            return fractOf(args[0]);
        }
        if (fn == "smoothstep") {
            need(3);
            return smoothstepOf(args[0], args[1], args[2]);
        }
        if (fn == "fit") {
            need(5);
            return fitOf(args[0], args[1], args[2], args[3], args[4]);
        }
        if (fn == "hsv" || fn == "hsl") {
            need(4);
            return fn == "hsv" ? hsvOf(args[0], args[1], args[2], args[3]) : hslOf(args[0], args[1], args[2], args[3]);
        }
        fail("unknown function '" + fn + "'");
    }

    static constexpr float kPi = 3.14159265358979323846f;

    int clamp01(int v) {
        ExprGraph& g = spec_.graph;
        return g.binary(Op::min, g.binary(Op::max, v, g.constant(0.0f)), g.constant(1.0f));
    }

    int fractOf(int x) {
        ExprGraph& g = spec_.graph;
        return g.binary(Op::sub, x, g.unary(Op::floor, x));
    }

    // C's fmod: the remainder has the sign of a (a - b * trunc(a / b)).
    int fmodOf(int a, int b) {
        ExprGraph& g = spec_.graph;
        const int ratio = g.binary(Op::div, a, b);
        const int truncated = g.select(g.binary(Op::ge, ratio, g.constant(0.0f)), g.unary(Op::floor, ratio), g.unary(Op::ceil, ratio));
        return g.binary(Op::sub, a, g.binary(Op::mul, b, truncated));
    }

    // atan(y / x) moved into the right quadrant; 0 at the origin (as C's atan2(0, 0)).
    int atan2Of(int y, int x) {
        ExprGraph& g = spec_.graph;
        const int zero = g.constant(0.0f);
        const int pi = g.constant(kPi);
        const int q = g.unary(Op::atan, g.binary(Op::div, y, x));
        const int left = g.select(g.binary(Op::ge, y, zero), g.binary(Op::add, q, pi), g.binary(Op::sub, q, pi));
        const int turned = g.select(g.binary(Op::lt, x, zero), left, q);
        const int origin = g.binary(Op::logicalAnd, g.binary(Op::eq, x, zero), g.binary(Op::eq, y, zero));
        return g.select(origin, zero, turned);
    }

    // GLSL's smoothstep; equal edges give a step (0 below the edge, 1 at or above it).
    int smoothstepOf(int e0, int e1, int x) {
        ExprGraph& g = spec_.graph;
        const int t = clamp01(g.binary(Op::div, g.binary(Op::sub, x, e0), g.binary(Op::sub, e1, e0)));
        const int curve = g.binary(Op::mul, g.binary(Op::mul, t, t), g.binary(Op::sub, g.constant(3.0f), g.binary(Op::mul, g.constant(2.0f), t)));
        const int step = g.select(g.binary(Op::lt, x, e0), g.constant(0.0f), g.constant(1.0f));
        return g.select(g.binary(Op::eq, e0, e1), step, curve);
    }

    // Houdini's fit: x is clamped to the old range (whichever way round it is given), then mapped onto the new one. An empty old range
    // gives a step (nmin below it, nmax at or above it).
    int fitOf(int x, int omin, int omax, int nmin, int nmax) {
        ExprGraph& g = spec_.graph;
        const int low = g.binary(Op::min, omin, omax);
        const int high = g.binary(Op::max, omin, omax);
        const int held = g.binary(Op::min, g.binary(Op::max, x, low), high);
        const int t = g.binary(Op::div, g.binary(Op::sub, held, omin), g.binary(Op::sub, omax, omin));
        const int mapped = g.binary(Op::add, nmin, g.binary(Op::mul, g.binary(Op::sub, nmax, nmin), t));
        const int step = g.select(g.binary(Op::lt, x, omin), nmin, nmax);
        return g.select(g.binary(Op::eq, omin, omax), step, mapped);
    }

    // The channel argument rounded and held to 0 (r), 1 (g) or 2 (b), picking one of three constants.
    int byChannel(int channel, float r, float gr, float b) {
        ExprGraph& g = spec_.graph;
        const int c = g.unary(Op::floor, g.binary(Op::add, channel, g.constant(0.5f)));
        return g.select(g.binary(Op::le, c, g.constant(0.0f)), g.constant(r),
                        g.select(g.binary(Op::le, c, g.constant(1.0f)), g.constant(gr), g.constant(b)));
    }

    // k mod m for k >= 0 and m > 0, as floor division does it.
    int wrap(int k, float m) {
        ExprGraph& g = spec_.graph;
        const int size = g.constant(m);
        return g.binary(Op::sub, k, g.binary(Op::mul, size, g.unary(Op::floor, g.binary(Op::div, k, size))));
    }

    // One sRGB channel (0..1) of a colour given as hue (0..1, wrapping), saturation and value (held to 0..1):
    // v - v s max(0, min(k, 4 - k, 1)) with k = (n + 6h) mod 6, n = 5, 3, 1 for r, g, b.
    int hsvOf(int h, int s, int v, int channel) {
        ExprGraph& g = spec_.graph;
        const int sat = clamp01(s);
        const int val = clamp01(v);
        const int k = wrap(g.binary(Op::add, byChannel(channel, 5.0f, 3.0f, 1.0f), g.binary(Op::mul, fractOf(h), g.constant(6.0f))), 6.0f);
        const int ramp = g.binary(Op::max, g.constant(0.0f),
                                  g.binary(Op::min, g.binary(Op::min, k, g.binary(Op::sub, g.constant(4.0f), k)), g.constant(1.0f)));
        return clamp01(g.binary(Op::sub, val, g.binary(Op::mul, g.binary(Op::mul, val, sat), ramp)));
    }

    // The same from hue, saturation and lightness: l - a max(-1, min(k - 3, 9 - k, 1)) with k = (n + 12h) mod 12, a = s min(l, 1 - l),
    // n = 0, 8, 4 for r, g, b.
    int hslOf(int h, int s, int l, int channel) {
        ExprGraph& g = spec_.graph;
        const int sat = clamp01(s);
        const int light = clamp01(l);
        const int k = wrap(g.binary(Op::add, byChannel(channel, 0.0f, 8.0f, 4.0f), g.binary(Op::mul, fractOf(h), g.constant(12.0f))), 12.0f);
        const int a = g.binary(Op::mul, sat, g.binary(Op::min, light, g.binary(Op::sub, g.constant(1.0f), light)));
        const int ramp = g.binary(Op::max, g.constant(-1.0f),
                                  g.binary(Op::min, g.binary(Op::min, g.binary(Op::sub, k, g.constant(3.0f)), g.binary(Op::sub, g.constant(9.0f), k)),
                                           g.constant(1.0f)));
        return clamp01(g.binary(Op::sub, light, g.binary(Op::mul, a, ramp)));
    }

    // Recursive descent: a program nested thousands of levels deep would overflow the stack.
    static constexpr int maxNesting = 256;
    struct DepthGuard {
        explicit DepthGuard(Parser& p) : parser(p) {
            if (++parser.depth_ > maxNesting || stackHeadroom() < minimumStackHeadroom) parser.fail("expression is nested too deeply");
        }
        ~DepthGuard() { --parser.depth_; }
        Parser& parser;
    };

    const std::string& src_;
    const std::vector<std::string>& paramNames_;
    const std::map<std::string, float>& constants_;
    std::vector<WrangleParam>* declared_ = nullptr;
    std::map<std::string, int> declaredSlots_;
    std::map<std::string, int> rampSlots_;
    bool assigned_ = false;   // an assignment was seen: declarations must come before it
    int depth_ = 0;
    size_t pos_ = 0;
    KernelSpec spec_;
    std::map<int, int> current_;  // channel -> latest expression assigned this program
    std::map<std::string, int> locals_;  // '_name' temporaries: never a channel, never stored
};

}  // namespace

KernelSpec parseWrangle(const std::string& source, const std::vector<std::string>& paramNames, const std::map<std::string, float>& constants,
                        std::vector<WrangleParam>* declared) {
    return Parser(source, paramNames, constants, declared).run();
}

}  // namespace jitnodes
