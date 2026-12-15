#pragma once

#include <algorithm>
#include <utility>
#include <vector>

namespace jitnodes {

// A map kept as one vector of (key, value) pairs sorted by key: one allocation for all its entries instead of one each, and the same
// order as std::map when iterated. Lookups are a binary search. Adding or removing an entry moves the ones after it, and invalidates
// references to every entry: for small maps that are read far more than they change (a node's parameters).
template <class K, class V>
class FlatMap {
public:
    using value_type = std::pair<K, V>;
    using iterator = typename std::vector<value_type>::iterator;
    using const_iterator = typename std::vector<value_type>::const_iterator;
    using size_type = typename std::vector<value_type>::size_type;

    iterator begin() { return entries_.begin(); }
    iterator end() { return entries_.end(); }
    const_iterator begin() const { return entries_.begin(); }
    const_iterator end() const { return entries_.end(); }
    size_type size() const { return entries_.size(); }
    bool empty() const { return entries_.empty(); }

    iterator find(const K& key) {
        const iterator at = lowerBound(key);
        return at != entries_.end() && at->first == key ? at : entries_.end();
    }
    const_iterator find(const K& key) const {
        const const_iterator at = lowerBound(key);
        return at != entries_.end() && at->first == key ? at : entries_.end();
    }
    size_type count(const K& key) const { return find(key) != end() ? 1 : 0; }
    V& operator[](const K& key) {
        iterator at = lowerBound(key);
        if (at == entries_.end() || at->first != key) {
            at = entries_.insert(at, value_type(key, V()));
        }
        return at->second;
    }
    // Inserts `value` unless its key is there; returns the entry with that key.
    iterator insert(value_type value) {
        iterator at = lowerBound(value.first);
        if (at == entries_.end() || at->first != value.first) {
            at = entries_.insert(at, std::move(value));
        }
        return at;
    }
    size_type erase(const K& key) {
        const iterator at = find(key);
        if (at == entries_.end()) {
            return 0;
        }
        entries_.erase(at);
        return 1;
    }
    void shrinkToFit() { entries_.shrink_to_fit(); }
    bool operator==(const FlatMap& other) const { return entries_ == other.entries_; }
    bool operator!=(const FlatMap& other) const { return !(*this == other); }

private:
    iterator lowerBound(const K& key) {
        return std::lower_bound(entries_.begin(), entries_.end(), key, [](const value_type& e, const K& k) { return e.first < k; });
    }
    const_iterator lowerBound(const K& key) const {
        return std::lower_bound(entries_.begin(), entries_.end(), key, [](const value_type& e, const K& k) { return e.first < k; });
    }

    std::vector<value_type> entries_;
};

}  // namespace jitnodes
