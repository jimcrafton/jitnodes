#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "jitnodes/graph/subnet.h"

namespace jitnodes {

inline constexpr const char* instanceNodeType = "instance";
// A spare float of a definition: how many frames it is long. Without it, or with 0, it ends at its last key.
inline constexpr const char* definitionLengthParam = "cycleLength";

// What an instance shows of its definition as time goes by, the value of its `timeMode` parameter.
// @scriptable ignore=true
enum class InstanceTime { loop, once, frame };

// An instance of a subnet of the same document (docs/instances.md): it cooks to what that subnet makes. The node path parameter `source` names the
// subnet, its definition; the instance holds a copy of it with everything in it, which it brings in line when it cooks, redoing only the nodes
// that changed. Nothing of the copy is saved or kept by undo. The copies have the uids of the originals, so the last uid of a shape key made in
// the instance is that of a node of the definition.
//
// A parameter of a node in the definition is exposed under a name by the tag "expose:<name>=<param>" on that node. An instance with a spare float
// or a spare string of that name gives the parameter its own value; a float whose expression is `ch()` of that very parameter follows it instead.
//
// The definition is cooked at the instance's own time. `timeMode` (InstanceTime) says how it runs: over and over, once and then held, or
// held at the frame `timeFrame`. It starts `timeOffset` frames into the document and runs at `timeSpeed`; the speed and the frame may be keyed.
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

    // Whether its last cook gave an exposed parameter a value of its own.
    bool hasOwnValues() const { return !overrides_.empty(); }

    InstanceTime timeMode() const;
    // How many frames its definition is long; 0 when it has no keys and no length of its own.
    double lengthInFrames() const;
    // The frame of the definition it shows at frame `frame` of the network it is in.
    double frameAt(double frame) const;
    // The frame its definition would be at if it neither looped nor ended.
    double positionAt(double frame) const;

    void settleInside(double time) override;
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

    // The positions a keyed speed has reached at whole frames, from frame 0 on and back from it.
    struct Travel {
        std::uint64_t revision = 0;
        std::uint64_t own = 0;
        double fps = 0.0;
        std::shared_ptr<const void> animLayers;
        std::vector<double> ahead;
        std::vector<double> behind;
    };

    double travelled(double frame) const;
    double innerTime(double outer) const;
    // Whether the spare float's expression reads the exposed parameter and does nothing to it.
    bool followsParam(const std::string& name, const Exposed& at) const;
    void bringInLine(const SubnetNode& source);
    void follow(const std::shared_ptr<const GraphSnapshot>& wanted);
    void findExposed(Network& copy, const GraphSnapshot& original);
    void applyOverrides();
    void dropOverrides();

    std::set<std::string> following_;
    std::shared_ptr<const GraphSnapshot> held_;   // what the copy was last made equal to, the overrides aside
    std::vector<Exposed> exposed_;
    std::vector<Override> overrides_;             // those the copy has now
    // The last shared cook it took, with its own shape keys: the same geometry again lets a merge keep what it knows of it.
    GeometryHandle taken_;
    std::string takenPrefix_;
    GeometryHandle keyed_;
    std::optional<double> settledAt_;             // the time the copy's values are at since the cook that took it
    mutable std::mutex travelMutex_;
    mutable Travel travel_;
};

// The parts of an "expose:<name>=<param>" tag; false for another tag.
bool parseExposeTag(const std::string& tag, std::string& name, std::string& param);
std::string exposeTag(const std::string& name, const std::string& param);

}  // namespace jitnodes
