#pragma once

#include <condition_variable>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "jitnodes/geo/geometry.h"
#include "jitnodes/graph/animLayers.h"
#include "jitnodes/graph/serialize.h"

namespace jitnodes {

class Network;
class SubnetNode;

// What instances made, kept by the root network so that instances that would make the same take it (docs/instances.md). Any number of threads
// may use it.
class InstanceCooks {
public:
    // Everything that decides what an instance without values of its own makes.
    struct Key {
        std::vector<std::shared_ptr<const GraphSnapshot>> definitions;   // its own, then those it reaches
        std::shared_ptr<const std::vector<AnimLayer>> animLayers;
        double time = 0.0;
        double fps = 0.0;
        std::uint64_t plain = 0;
        bool stamped = false;
        bool operator==(const Key& other) const;
    };
    struct Made {
        GeometryHandle geometry;
        std::string prefix;   // what its shape keys start with
    };

    // `definition` is a node of `root`. nullopt when what it makes depends on where the instance is or on something that is no definition.
    std::optional<Key> keyFor(const Network& root, const SubnetNode& definition, double time, double fps);

    // What was made for `key`, waiting for a thread that is making it. nullopt: the caller makes it, and says so with finish or abandon.
    std::optional<Made> take(const Key& key);
    void finish(const Key& key, Made made);
    void abandon(const Key& key);
    void clear();

    size_t madeCount() const;
    size_t takenCount() const;

private:
    // What a definition reads, found in its snapshot.
    struct Reach {
        std::shared_ptr<const GraphSnapshot> of;
        bool contained = true;             // reads nothing but itself and `names`
        bool followsTime = false;
        std::vector<std::string> names;    // other nodes of the root network
    };
    struct Entry {
        Key key;
        bool done = false;
        Made made;
        size_t bytes = 0;
    };
    Reach reachOf(const std::shared_ptr<const GraphSnapshot>& whole);
    static void collectReach(const GraphSnapshot& graph, int level, const std::string& own, Reach& reach);
    std::list<Entry>::iterator find(const Key& key);

    static constexpr size_t kMostEntries = 256;
    static constexpr size_t kMostBytes = size_t(256) << 20;

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::list<Entry> entries_;   // the latest used first
    size_t bytes_ = 0;
    size_t made_ = 0;
    size_t taken_ = 0;
    std::map<std::uint32_t, Reach> reach_;   // by the definition's uid
};

}  // namespace jitnodes
