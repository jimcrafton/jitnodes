#include "jitnodes/geo/geometry.h"

#include <algorithm>
#include <stdexcept>
#include <unordered_set>

namespace jitnodes {

Geometry::Geometry() {
    pointAttribs_.try_emplace("x");
    pointAttribs_.try_emplace("y");
}

void Geometry::resizePoints(size_t n) {
    if (n < pointCount_ && vertices_ != nullptr) {
        for (const Primitive& p : primitives_) {
            if (!p.indexed) continue;
            for (const uint32_t i : primPoints(p))
                if (i >= n) throw std::runtime_error("point " + std::to_string(i) + " belongs to an indexed primitive and cannot be cut off");
        }
    }
    for (auto& [name, array] : pointAttribs_) array.resize(n);
    pointCount_ = n;
}

const std::vector<uint32_t>& Geometry::vertices() const {
    static const std::vector<uint32_t> none;
    return vertices_ != nullptr ? *vertices_ : none;
}

void Geometry::setVertices(std::vector<uint32_t> vertices) {
    vertices_ = vertices.empty() ? nullptr : std::make_shared<std::vector<uint32_t>>(std::move(vertices));
    for (const Primitive& p : primitives_) {
        const std::string problem = p.indexed ? primitiveProblem(p) : std::string();
        if (!problem.empty()) throw std::runtime_error(problem);
    }
}

void Geometry::addVertices(const std::vector<uint32_t>& more, size_t pointBase) {
    if (vertices_ == nullptr) vertices_ = std::make_shared<std::vector<uint32_t>>();
    else if (vertices_.use_count() > 1) vertices_ = std::make_shared<std::vector<uint32_t>>(*vertices_);
    const size_t at = vertices_->size();
    vertices_->insert(vertices_->end(), more.begin(), more.end());
    if (pointBase != 0) {
        for (size_t i = at; i < vertices_->size(); ++i) (*vertices_)[i] += static_cast<uint32_t>(pointBase);
    }
}

std::string Geometry::primitiveProblem(const Primitive& p) const {
    const uint64_t end = static_cast<uint64_t>(p.start) + p.count;
    const uint32_t cell = cellPoints(p.kind);
    if (!p.indexed) {
        if (cell != 0) return "a mesh primitive must be indexed";
        return end > pointCount_ ? "a primitive has points outside the geometry" : "";
    }
    if (end > vertices().size()) return "an indexed primitive goes past the end of the vertex list";
    if (p.count == 0) return "an indexed primitive has no points";
    if (cell != 0 && p.count % cell != 0) return "a mesh primitive has " + std::to_string(p.count) + " points, not a multiple of " + std::to_string(cell);
    if (cell != 0 && p.closed) return "a mesh primitive cannot be closed";
    if (p.kind == PrimKind::cubic && cubicSegments(p) == 0) return "an indexed curve cannot have " + std::to_string(p.count) + " points";
    for (const uint32_t i : primPoints(p))
        if (i >= pointCount_) return "an indexed primitive names point " + std::to_string(i) + ", and there are " + std::to_string(pointCount_);
    return "";
}

void Geometry::addIndexedPrimitive(PrimKind kind, const std::vector<uint32_t>& points, bool closed) {
    const size_t before = vertices().size();
    addVertices(points, 0);
    try {
        addPrimitive({static_cast<uint32_t>(before), static_cast<uint32_t>(points.size()), closed, kind, true});
    } catch (...) {
        if (before == 0) vertices_ = nullptr;
        else vertices_->resize(before);
        throw;
    }
}

void Geometry::addPrimitive(const Primitive& p) {
    if (p.indexed || cellPoints(p.kind) != 0) {
        const std::string problem = primitiveProblem(p);
        if (!problem.empty()) throw std::runtime_error(problem);
    }
    primitives_.push_back(p);
    for (auto& [name, array] : primAttribs_) array.resize(primitives_.size());
}

bool Geometry::removeAttrib(AttribClass cls, const std::string& name) {
    if (cls == AttribClass::point && (name == "x" || name == "y")) {
        throw std::runtime_error("the point positions x and y cannot be removed");
    }
    return attribMap(cls).erase(name) != 0;
}

AttribArray& Geometry::attrib(AttribClass cls, const std::string& name, AttribType type) {
    auto& map = attribMap(cls);
    auto [it, inserted] = map.try_emplace(name, type);
    if (inserted) it->second.resize(count(cls));
    else if (it->second.type() != type) throw std::runtime_error("attribute '" + name + "' already exists with a different type");
    return it->second;
}

AttribArray& Geometry::attribLike(AttribClass cls, const std::string& name, const AttribArray& like) {
    auto& map = attribMap(cls);
    const bool existed = map.count(name) != 0;
    AttribArray& a = attrib(cls, name, like.type());
    if (!existed && like.type() == AttribType::string) a.setTable(like.tableHandle());
    return a;
}

void Geometry::checkStrings() const {
    for (AttribClass cls : {AttribClass::point, AttribClass::primitive}) {
        for (const auto& [name, array] : attribMap(cls)) {
            if (array.type() != AttribType::string) continue;
            const size_t tableSize = array.table().size();
            const int32_t* ids = array.ints().data();
            for (size_t i = 0; i < array.size(); ++i)
                if (ids[i] < 0 || static_cast<size_t>(ids[i]) >= tableSize)
                    throw std::runtime_error("string attribute '" + name + "' has an id outside its table at element " + std::to_string(i));
        }
    }
}

const AttribArray* Geometry::findAttrib(AttribClass cls, const std::string& name) const {
    const auto& map = attribMap(cls);
    auto it = map.find(name);
    return it == map.end() ? nullptr : &it->second;
}

const std::map<std::string, AttribArray>& Geometry::attribs(AttribClass cls) const { return attribMap(cls); }

const AlignedArray<float>* Geometry::findPointAttrib(const std::string& name) const {
    const AttribArray* a = findAttrib(AttribClass::point, name);
    return a ? &a->floats() : nullptr;
}

void Geometry::addVectorAttrib(AttribClass cls, const std::string& name, int tupleSize) {
    if (tupleSize < 2 || tupleSize > 4) throw std::runtime_error("vector attribute tuple size must be 2..4");
    static const char* components[] = {"x", "y", "z", "w"};
    for (int i = 0; i < tupleSize; ++i) attrib(cls, name + "." + components[i]);
}

void Geometry::addShapePrimitive(const Primitive& p, const std::string& key) {
    addPrimitive(p);
    if (!key.empty()) setShapeKey(primitives_.size() - 1, key);
}

void Geometry::setShapeKey(size_t prim, const std::string& key) {
    if (prim >= primitives_.size()) throw std::out_of_range("setShapeKey: primitive " + std::to_string(prim) + " does not exist");
    if (key.empty() && !hasShapeKeys()) return;
    AttribArray& a = attrib(AttribClass::primitive, shapeKeyAttrib, AttribType::string);
    const int32_t id = a.intern(key);
    a.ints()[prim] = id;
}

const std::string& Geometry::shapeKey(size_t prim) const {
    static const std::string none;
    const AttribArray* a = findAttrib(AttribClass::primitive, shapeKeyAttrib);
    if (!a || prim >= a->size()) return none;
    return a->stringAt(prim);
}

bool Geometry::hasAnonymousPrimitives() const {
    if (primitives_.empty()) return false;
    if (!hasShapeKeys()) return true;
    for (size_t i = 0; i < primitives_.size(); ++i)
        if (shapeKey(i).empty()) return true;
    return false;
}

size_t Geometry::stampAnonymousShapes(const std::string& base) {
    size_t stamped = 0;
    for (size_t i = 0; i < primitives_.size(); ++i) {
        if (!shapeKey(i).empty()) continue;
        setShapeKey(i, base + "#p" + std::to_string(i));
        ++stamped;
    }
    return stamped;
}

std::vector<ShapeRange> Geometry::shapes() const {
    const size_t n = primitives_.size();
    std::vector<ShapeRange> out;
    out.reserve(n);
    const AttribArray* a = findAttrib(AttribClass::primitive, shapeKeyAttrib);
    if (!a || a->size() != n) {
        for (size_t i = 0; i < n; ++i) out.push_back({static_cast<uint32_t>(i), 1, {}});
        return out;
    }
    const StringTable& table = a->table();
    const int32_t* ids = a->ints().data();
    int32_t previous = 0;
    for (size_t i = 0; i < n; ++i) {
        const int32_t id = ids[i];
        if (id != 0 && id == previous) {
            ++out.back().count;
        } else {
            if (id < 0 || static_cast<size_t>(id) >= table.size()) throw std::runtime_error("shape key id is outside its table");
            out.push_back({static_cast<uint32_t>(i), 1, id == 0 ? std::string_view() : std::string_view(table[static_cast<size_t>(id)])});
        }
        previous = id;
    }
    return out;
}

std::vector<uint32_t> Geometry::shapeOfPrimitive() const {
    std::vector<uint32_t> out(primitives_.size());
    uint32_t shape = 0;
    for (const ShapeRange& range : shapes()) {
        for (uint32_t i = 0; i < range.count; ++i) out[range.first + i] = shape;
        ++shape;
    }
    return out;
}

const ShapeRange* Geometry::findShape(const std::vector<ShapeRange>& shapes, std::string_view key) {
    if (key.empty()) return nullptr;
    for (const ShapeRange& range : shapes)
        if (range.key == key) return &range;
    return nullptr;
}

void Geometry::checkShapes() const {
    const AttribArray* a = findAttrib(AttribClass::primitive, shapeKeyAttrib);
    if (!a) return;
    if (a->size() != primitives_.size()) throw std::runtime_error("shape key attribute does not have one entry per primitive");
    const StringTable& table = a->table();
    const int32_t* ids = a->ints().data();
    std::unordered_set<int32_t> seen;
    int32_t previous = 0;
    for (size_t i = 0; i < primitives_.size(); ++i) {
        const int32_t id = ids[i];
        if (id < 0 || static_cast<size_t>(id) >= table.size()) throw std::runtime_error("shape key id is outside its table at primitive " + std::to_string(i));
        if (id != 0 && id != previous && !seen.insert(id).second)
            throw std::runtime_error("shape key '" + table[static_cast<size_t>(id)] + "' comes back at primitive " + std::to_string(i));
        previous = id;
    }
}

AttribArray& Geometry::createGroup(AttribClass cls, const std::string& name) {
    return attrib(cls, "group." + name, AttribType::int32);
}

bool Geometry::inGroup(AttribClass cls, const std::string& name, size_t index) const {
    const AttribArray* a = findAttrib(cls, "group." + name);
    return a && index < a->size() && a->at(index) != 0.0f;
}

float Geometry::detail(const std::string& name, float fallback) const {
    auto it = detail_.find(name);
    return it == detail_.end() ? fallback : it->second;
}

void Geometry::append(const Geometry& other) {
    const size_t pointBase = pointCount_;
    const size_t primBase = primitives_.size();

    for (AttribClass cls : {AttribClass::point, AttribClass::primitive})
        for (const auto& [name, array] : other.attribMap(cls)) attribLike(cls, name, array);

    resizePoints(pointBase + other.pointCount_);
    const size_t vertexBase = vertices().size();
    if (other.vertices_ != nullptr) {
        if (vertices_ == nullptr && pointBase == 0) vertices_ = other.vertices_;
        else addVertices(*other.vertices_, pointBase);
    }
    for (Primitive p : other.primitives_) {
        p.start += static_cast<uint32_t>(p.indexed ? vertexBase : pointBase);
        primitives_.push_back(p);
    }
    for (auto& [name, array] : primAttribs_) array.resize(primitives_.size());

    for (const auto& [name, array] : other.pointAttribs_) pointAttribs_.at(name).copyFrom(pointBase, array);
    for (const auto& [name, array] : other.primAttribs_) primAttribs_.at(name).copyFrom(primBase, array);
    for (const auto& [name, value] : other.detail_) detail_.try_emplace(name, value);
}

Geometry Geometry::concat(const std::vector<const Geometry*>& parts, ThreadPool* pool, MergedTables* tables) {
    Geometry out;
    size_t totalPoints = 0;
    size_t totalPrims = 0;
    size_t totalVertices = 0;
    for (const Geometry* g : parts) {
        totalVertices += g->vertices().size();
        totalPoints += g->pointCount_;
        totalPrims += g->primitives_.size();
    }

    out.primitives_.reserve(totalPrims);
    struct VertexCopy {
        const std::vector<uint32_t>* src;
        size_t at, pointBase;
    };
    std::vector<VertexCopy> vertexCopies;
    size_t pointBase = 0;
    size_t vertexBase = 0;
    for (const Geometry* g : parts) {
        for (Primitive p : g->primitives_) {
            p.start += static_cast<uint32_t>(p.indexed ? vertexBase : pointBase);
            out.primitives_.push_back(p);
        }
        if (g->vertices_ != nullptr) {
            vertexCopies.push_back({g->vertices_.get(), vertexBase, pointBase});
            if (pointBase == 0 && g->vertices_->size() == totalVertices) out.vertices_ = g->vertices_;   // the only list, as it is
        }
        vertexBase += g->vertices().size();
        pointBase += g->pointCount_;
    }
    if (out.vertices_ != nullptr) vertexCopies.clear();
    else if (totalVertices > 0) out.vertices_ = std::make_shared<std::vector<uint32_t>>(totalVertices);
    out.resizePoints(totalPoints);

    for (AttribClass cls : {AttribClass::point, AttribClass::primitive})
        for (const Geometry* g : parts)
            for (const auto& [name, array] : g->attribMap(cls)) out.attribLike(cls, name, array);

    // The tables are merged here, one part after another, so the parallel copies below never change a table.
    struct Copy {
        AttribArray* dst;
        size_t offset;
        const AttribArray* src;
        MergedTables::Ids remap;
    };
    std::vector<Copy> copies;
    MergedTables merged;
    if (tables != nullptr) {
        for (AttribClass cls : {AttribClass::point, AttribClass::primitive}) {
            for (auto& [name, array] : out.attribMap(cls)) {
                const auto kept = tables->columns.find({cls, name});
                if (array.type() != AttribType::string || kept == tables->columns.end()) continue;
                size_t wanted = 0;
                for (const Geometry* g : parts) {
                    const AttribArray* part = g->findAttrib(cls, name);
                    wanted += part != nullptr && part->type() == AttribType::string ? part->table().size() : 0;
                }
                if (kept->second.table->size() <= 2 * wanted) array.setTable(kept->second.table);
                else tables->columns.erase(kept);
            }
        }
    }
    auto addCopy = [&](AttribClass cls, const std::string& name, size_t offset, const AttribArray& src) {
        AttribArray& dst = out.attribMap(cls).at(name);
        Copy c{&dst, offset, &src, {}};
        if (src.type() == AttribType::string) {
            MergedTables::Ids known;
            if (tables != nullptr) {
                known = merged.columns[{cls, name}].parts[src.tableHandle()];
                const auto kept = tables->columns.find({cls, name});
                if (!known && kept != tables->columns.end()) {
                    const auto part = kept->second.parts.find(src.tableHandle());
                    if (part != kept->second.parts.end()) known = part->second;
                }
            }
            c.remap = known ? known : std::make_shared<const std::vector<int32_t>>(dst.mergeTable(src));
            if (tables != nullptr) merged.columns[{cls, name}].parts[src.tableHandle()] = c.remap;
        }
        copies.push_back(std::move(c));
    };
    size_t pointOffset = 0;
    size_t primOffset = 0;
    for (const Geometry* g : parts) {
        for (const auto& [name, array] : g->pointAttribs_) addCopy(AttribClass::point, name, pointOffset, array);
        for (const auto& [name, array] : g->primAttribs_) addCopy(AttribClass::primitive, name, primOffset, array);
        for (const auto& [name, value] : g->detail_) out.detail_.try_emplace(name, value);
        pointOffset += g->pointCount_;
        primOffset += g->primitives_.size();
    }
    if (tables != nullptr) {
        for (auto& [column, held] : merged.columns) held.table = out.attribMap(column.first).at(column.second).tableHandle();
        *tables = std::move(merged);
    }

    auto run = [&](size_t i) {
        if (i >= copies.size()) {
            const VertexCopy& v = vertexCopies[i - copies.size()];
            std::transform(v.src->begin(), v.src->end(), out.vertices_->begin() + static_cast<std::ptrdiff_t>(v.at),
                           [&v](uint32_t point) { return point + static_cast<uint32_t>(v.pointBase); });
            return;
        }
        Copy& c = copies[i];
        if (c.src->type() == AttribType::string) c.dst->copyIds(c.offset, *c.src, *c.remap);
        else c.dst->copyFrom(c.offset, *c.src);
    };
    const size_t jobs = copies.size() + vertexCopies.size();
    if (pool && jobs > 1) pool->parallelFor(jobs, run);
    else
        for (size_t i = 0; i < jobs; ++i) run(i);
    return out;
}

size_t Geometry::memoryBytes() const {
    size_t bytes = primitives_.capacity() * sizeof(Primitive) + (vertices_ != nullptr ? vertices_->capacity() * sizeof(uint32_t) : 0);
    for (const std::map<std::string, AttribArray>* map : {&pointAttribs_, &primAttribs_}) {
        for (const auto& entry : *map) {
            const AttribArray& a = entry.second;
            bytes += a.paddedSize() * sizeof(float);   // floats and ints are both four bytes
            if (a.type() == AttribType::string) {
                for (size_t i = 0; i < a.table().size(); ++i) bytes += a.table()[i].capacity() + sizeof(std::string);
            }
        }
    }
    return bytes;
}

size_t Geometry::unsharedBytes(const Geometry& other) const {
    if (this == &other) {
        return 0;
    }
    size_t bytes = primitives_.capacity() * sizeof(Primitive);
    if (vertices_ != nullptr && vertices_ != other.vertices_) bytes += vertices_->capacity() * sizeof(uint32_t);
    for (const AttribClass cls : {AttribClass::point, AttribClass::primitive}) {
        const std::map<std::string, AttribArray>& theirs = other.attribMap(cls);
        for (const auto& [name, column] : attribMap(cls)) {
            const auto found = theirs.find(name);
            const AttribArray* match = found != theirs.end() && found->second.type() == column.type() ? &found->second : nullptr;
            if (match == nullptr || !column.sharesStorageWith(*match)) {
                bytes += column.paddedSize() * sizeof(float);
            }
            if (column.type() == AttribType::string && (match == nullptr || column.tableHandle() != match->tableHandle())) {
                for (size_t i = 0; i < column.table().size(); ++i) {
                    bytes += column.table()[i].capacity() + sizeof(std::string);
                }
            }
        }
    }
    return bytes;
}

bool sameGeometry(const Geometry& a, const Geometry& b) {
    if (a.pointCount() != b.pointCount() || a.primitiveCount() != b.primitiveCount() || a.details() != b.details()) return false;
    for (size_t i = 0; i < a.primitiveCount(); ++i) {
        const Primitive& p = a.primitives()[i];
        const Primitive& q = b.primitives()[i];
        if (p.start != q.start || p.count != q.count || p.closed != q.closed || p.kind != q.kind || p.indexed != q.indexed) return false;
    }
    if (a.verticesHandle() != b.verticesHandle() && a.vertices() != b.vertices()) return false;
    for (AttribClass cls : {AttribClass::point, AttribClass::primitive}) {
        const auto& left = a.attribs(cls);
        const auto& right = b.attribs(cls);
        if (left.size() != right.size()) return false;
        for (auto l = left.begin(), r = right.begin(); l != left.end(); ++l, ++r) {
            if (l->first != r->first || l->second.type() != r->second.type() || l->second.size() != r->second.size()) return false;
            if (l->second.sharesStorageWith(r->second)) continue;
            if (l->second.type() == AttribType::string) {
                for (size_t i = 0; i < l->second.size(); ++i)
                    if (l->second.stringAt(i) != r->second.stringAt(i)) return false;
                continue;
            }
            for (size_t i = 0; i < l->second.size(); ++i)
                if (l->second.at(i) != r->second.at(i)) return false;
        }
    }
    return true;
}

}  // namespace jitnodes
