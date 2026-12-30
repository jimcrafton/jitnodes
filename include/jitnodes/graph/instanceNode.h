#pragma once

#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "jitnodes/graph/subnet.h"

namespace jitnodes {

inline constexpr const char* instanceNodeType = "instance";

// An instance of a subnet of the same document (docs/instances.md): it cooks to what that subnet makes. The node path parameter `source` names the
// subnet, its definition; the instance holds a copy of it with everything in it, which it brings in line when it cooks, redoing only the nodes
// that changed. Nothing of the copy is saved or kept by undo. The copies have the uids of the originals, so the last uid of a shape key made in
// the instance is that of a node of the definition.
//
// A parameter of a node in the definition is exposed under a name by the tag "expose:<name>=<param>" on that node. An instance with a spare float
// or a spare string of that name gives the parameter its own value.
// @scriptable ignore=true
class InstanceNode : public AssetNode {
public:
    InstanceNode();

    // The definition: its network and id, or a null network when `source` is empty or names no subnet.
    std::pair<const Network*, NodeId> definition() const;

    // A spare string that follows is not given to the definition's copy. Setting the string to something else ends that.
    bool follows(const std::string& name) const { return following_.count(name) != 0; }
    // Gives it the text the definition has now, for whoever shows it, and makes it follow. Throws when it is no spare string.
    void followString(const std::string& name, const std::string& text);

    void onAttached(Network& owner) override;
    void save(NodeWriter& out) const override;
    void load(NodeReader& in) override;
    // Empty geometry without a definition. Throws std::runtime_error when the definition contains an instance of itself.
    GeometryHandle cook(CookContext& ctx, const std::vector<GeometryHandle>& inputs) override;

protected:
    void stringChanged(const std::string& name) override;

private:
    // A node of the copy with an exposed parameter.
    struct Exposed {
        Network* network = nullptr;
        NodeId node = invalidNodeId;
        std::string param;
        std::string name;
        std::shared_ptr<const Node> original;
    };
    struct Override {
        size_t exposed = 0;   // index in exposed_
        bool text = false;
        float number = 0.0f;
        std::string string;
    };

    void follow(const std::shared_ptr<const GraphSnapshot>& wanted);
    void findExposed(Network& copy, const GraphSnapshot& original);
    void applyOverrides();
    void dropOverrides();

    std::set<std::string> following_;
    std::shared_ptr<const GraphSnapshot> held_;   // what the copy was last made equal to, the overrides aside
    std::vector<Exposed> exposed_;
    std::vector<Override> overrides_;             // those the copy has now
};

// The parts of an "expose:<name>=<param>" tag; false for another tag.
bool parseExposeTag(const std::string& tag, std::string& name, std::string& param);
std::string exposeTag(const std::string& name, const std::string& param);

}  // namespace jitnodes
