#include "instanceCooks.h"

#include <algorithm>
#include <set>

#include "jitnodes/graph/instanceNode.h"
#include "jitnodes/graph/network.h"
#include "jitnodes/graph/paramPath.h"

namespace jitnodes {

bool InstanceCooks::Key::operator==(const Key& other) const {
    return time == other.time && fps == other.fps && plain == other.plain && stamped == other.stamped && animLayers == other.animLayers &&
           definitions == other.definitions;
}

void InstanceCooks::collectReach(const GraphSnapshot& graph, int level, const std::string& own, Reach& reach) {
    static const std::string link = std::string(nodePathFunction) + "(";
    for (const auto& [id, snapshot] : graph.nodes) {
        const Node& node = *snapshot.state;
        const bool instance = snapshot.meta->type == instanceNodeType;
        reach.followsTime = reach.followsTime || node.dependsOnPlayhead();
        for (const std::string& name : node.floatNames()) {
            if (node.isAnimated(name) && (node.expression(name).empty() || !node.animLayersOf(name).empty())) {
                reach.followsTime = true;
            }
        }
        node.forEachExpression([&](const std::string& expression) {
            reach.followsTime = reach.followsTime || expression.find("time") != std::string::npos || expression.find("frame") != std::string::npos;
            for (const PathSpan& span : pathSpansIn(expression)) {
                const std::optional<ParamPath> path = pathOfSpan(expression, span);
                // Places on the page, a link's included, follow the subnets around the instance; an instance reads no place through its link.
                if (!path || (span.node && !(instance && expression.compare(0, link.size(), link) == 0))) {
                    reach.contained = false;
                } else if (path->absolute) {
                    if (path->nodes.front() != own) {
                        reach.names.push_back(path->nodes.front());
                    }
                } else if (path->up > level) {
                    reach.contained = false;
                }
            }
        });
        if (level == 0) {
            node.forEachExpression([&](const std::string&) { reach.contained = false; });
        }
        if (snapshot.child) {
            collectReach(*snapshot.child, level + 1, own, reach);
        }
    }
}

InstanceCooks::Reach InstanceCooks::reachOf(const std::shared_ptr<const GraphSnapshot>& whole) {
    const NodeSnapshot& top = whole->nodes.at(1);
    const std::uint32_t uid = top.state->uid();
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto known = reach_.find(uid);
        if (known != reach_.end() && known->second.of == whole) {
            return known->second;
        }
    }
    Reach reach;
    reach.of = whole;
    collectReach(*whole, 0, top.meta->name, reach);
    std::sort(reach.names.begin(), reach.names.end());
    reach.names.erase(std::unique(reach.names.begin(), reach.names.end()), reach.names.end());
    const std::lock_guard<std::mutex> lock(mutex_);
    reach_[uid] = reach;
    return reach;
}

std::optional<InstanceCooks::Key> InstanceCooks::keyFor(const Network& root, const SubnetNode& definition, double time, double fps) {
    Key key;
    bool followsTime = false;
    std::set<const SubnetNode*> seen{&definition};
    std::vector<const SubnetNode*> open{&definition};
    for (size_t at = 0; at < open.size(); ++at) {
        const Reach reach = reachOf(open[at]->wholeSnapshot());
        if (!reach.contained) {
            return std::nullopt;
        }
        key.definitions.push_back(reach.of);
        followsTime = followsTime || reach.followsTime;
        for (const std::string& name : reach.names) {
            const NodeId id = root.findNode(name);
            const auto* other = id != invalidNodeId ? dynamic_cast<const SubnetNode*>(&root.node(id)) : nullptr;
            // Only what nothing is wired to is a definition; a subnet that is drawn may hold the instance itself.
            if (other == nullptr || other->isAssetInstance() || !root.consumersOf(id).empty()) {
                return std::nullopt;
            }
            if (seen.insert(other).second) {
                open.push_back(other);
            }
        }
    }
    key.animLayers = root.sharedAnimLayers();
    key.time = followsTime ? time : 0.0;
    key.fps = fps;
    key.plain = root.plainInstancesRevision();
    key.stamped = root.stampAnonymousShapes();
    return key;
}

std::list<InstanceCooks::Entry>::iterator InstanceCooks::find(const Key& key) {
    return std::find_if(entries_.begin(), entries_.end(), [&](const Entry& entry) { return entry.key == key; });
}

std::optional<InstanceCooks::Made> InstanceCooks::take(const Key& key) {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        const auto found = find(key);
        if (found == entries_.end()) {
            entries_.push_front(Entry{key, false, {}, 0});
            return std::nullopt;
        }
        if (found->done) {
            entries_.splice(entries_.begin(), entries_, found);
            ++taken_;
            return found->made;
        }
        changed_.wait(lock);
    }
}

void InstanceCooks::finish(const Key& key, Made made) {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = find(key);
        if (found != entries_.end()) {
            found->bytes = made.geometry ? made.geometry->memoryBytes() : 0;
            found->made = std::move(made);
            found->done = true;
            bytes_ += found->bytes;
            ++made_;
        }
        // What an earlier state of the definition made goes, then what was not used for longest.
        const std::uint32_t uid = key.definitions.front()->nodes.at(1).state->uid();
        for (auto entry = entries_.begin(); entry != entries_.end();) {
            const bool old = entry->done && entry->key.definitions != key.definitions && entry->key.definitions.front()->nodes.at(1).state->uid() == uid;
            if (old) {
                bytes_ -= entry->bytes;
                entry = entries_.erase(entry);
            } else {
                ++entry;
            }
        }
        for (auto entry = entries_.end(); entry != entries_.begin() && (entries_.size() > kMostEntries || bytes_ > kMostBytes);) {
            --entry;
            if (entry->done) {
                bytes_ -= entry->bytes;
                entry = entries_.erase(entry);
            }
        }
    }
    changed_.notify_all();
}

void InstanceCooks::abandon(const Key& key) {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = find(key);
        if (found != entries_.end() && !found->done) {
            entries_.erase(found);
        }
    }
    changed_.notify_all();
}

void InstanceCooks::clear() {
    const std::lock_guard<std::mutex> lock(mutex_);
    entries_.remove_if([](const Entry& entry) { return entry.done; });
    bytes_ = 0;
}

size_t InstanceCooks::madeCount() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return made_;
}

size_t InstanceCooks::takenCount() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return taken_;
}

}  // namespace jitnodes
