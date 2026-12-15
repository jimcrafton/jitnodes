#pragma once

#include <memory>
#include <stdexcept>
#include <utility>

namespace jitnodes {

// A standard associative container (std::map, std::set) that allocates nothing while it is empty. MSVC's map and set allocate their head
// node even when empty, and a node has several that nearly always are. Reads of an empty one see a shared empty container; the first
// write makes its own. The interface is the part of the container's that the graph code uses.
template <class C>
class LazyContainer {
public:
    using container_type = C;
    using iterator = typename C::iterator;
    using const_iterator = typename C::const_iterator;
    using key_type = typename C::key_type;
    using size_type = typename C::size_type;

    LazyContainer() = default;
    LazyContainer(const LazyContainer& other) : c_(copyOf(other.c_)) {}
    LazyContainer(LazyContainer&&) noexcept = default;
    LazyContainer& operator=(const LazyContainer& other) {
        if (this != &other) {
            c_ = copyOf(other.c_);
        }
        return *this;
    }
    LazyContainer& operator=(LazyContainer&&) noexcept = default;
    LazyContainer& operator=(C values) {
        if (values.empty()) {
            c_.reset();
        } else {
            c_ = std::make_unique<C>(std::move(values));
        }
        return *this;
    }

    const C& get() const { return c_ ? *c_ : none(); }
    operator const C&() const { return get(); }
    C& edit() {
        if (!c_) {
            c_ = std::make_unique<C>();
        }
        return *c_;
    }

    bool empty() const { return !c_ || c_->empty(); }
    size_type size() const { return c_ ? c_->size() : 0; }
    size_type count(const key_type& key) const { return c_ ? c_->count(key) : 0; }
    const_iterator begin() const { return get().begin(); }
    const_iterator end() const { return get().end(); }
    iterator begin() { return c_ ? c_->begin() : mutableNone().begin(); }
    iterator end() { return c_ ? c_->end() : mutableNone().end(); }
    const_iterator find(const key_type& key) const { return get().find(key); }
    iterator find(const key_type& key) { return c_ ? c_->find(key) : mutableNone().end(); }
    template <class... Args>
    auto emplace(Args&&... args) {
        return edit().emplace(std::forward<Args>(args)...);
    }
    template <class Value>
    auto insert(Value&& value) {
        return edit().insert(std::forward<Value>(value));
    }
    template <class It>
    void insert(It first, It last) {
        if (first != last) {
            edit().insert(first, last);
        }
    }
    size_type erase(const key_type& key) { return c_ ? c_->erase(key) : 0; }
    iterator erase(iterator at) { return c_->erase(at); }
    void clear() { c_.reset(); }
    // Maps only.
    auto& operator[](const key_type& key) { return edit()[key]; }
    const auto& at(const key_type& key) const {
        if (!c_) {
            throw std::out_of_range("no such key");
        }
        return c_->at(key);
    }
    auto& at(const key_type& key) {
        if (!c_) {
            throw std::out_of_range("no such key");
        }
        return c_->at(key);
    }
    bool operator==(const LazyContainer& other) const { return get() == other.get(); }
    bool operator!=(const LazyContainer& other) const { return !(*this == other); }

private:
    static std::unique_ptr<C> copyOf(const std::unique_ptr<C>& from) { return from && !from->empty() ? std::make_unique<C>(*from) : nullptr; }
    static const C& none() {
        static const C empty;
        return empty;
    }
    // Only ever read: begin() == end() on it, so nothing is written through its iterators.
    static C& mutableNone() {
        static C empty;
        return empty;
    }

    std::unique_ptr<C> c_;
};

}  // namespace jitnodes
