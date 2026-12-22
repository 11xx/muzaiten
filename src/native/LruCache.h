#pragma once

#include <cstddef>
#include <functional>
#include <list>
#include <optional>
#include <unordered_map>
#include <utility>

namespace muzaiten::native {

// Bounded cost-weighted LRU cache backed by std::list and std::unordered_map.
// Inserting an item whose cost exceeds maxCost drops the item without caching.
template <class Key, class Value, class Hash = std::hash<Key>, class KeyEqual = std::equal_to<Key>>
class LruCache {
public:
    explicit LruCache(size_t maxCost = 100) noexcept
        : maxCost_(maxCost)
    {
    }

    [[nodiscard]] size_t maxCost() const noexcept { return maxCost_; }
    [[nodiscard]] size_t totalCost() const noexcept { return totalCost_; }
    [[nodiscard]] size_t size() const noexcept { return items_.size(); }
    [[nodiscard]] bool empty() const noexcept { return items_.empty(); }

    void setMaxCost(size_t maxCost)
    {
        maxCost_ = maxCost;
        trim();
    }

    void clear() noexcept
    {
        index_.clear();
        items_.clear();
        totalCost_ = 0;
    }

    [[nodiscard]] bool contains(const Key &key) const
    {
        return index_.contains(key);
    }

    // Returns a pointer to the cached value and promotes it to most-recently-used.
    [[nodiscard]] Value *object(const Key &key)
    {
        auto it = index_.find(key);
        if (it == index_.end()) {
            return nullptr;
        }
        items_.splice(items_.begin(), items_, it->second);
        return &it->second->value;
    }

    [[nodiscard]] const Value *peek(const Key &key) const
    {
        auto it = index_.find(key);
        if (it == index_.end()) {
            return nullptr;
        }
        return &it->second->value;
    }

    bool insert(const Key &key, Value value, size_t cost = 1)
    {
        remove(key);
        if (cost > maxCost_) {
            return false;
        }
        items_.push_front(Entry{key, std::move(value), cost});
        index_.emplace(items_.front().key, items_.begin());
        totalCost_ += cost;
        trim();
        return true;
    }

    bool remove(const Key &key)
    {
        auto it = index_.find(key);
        if (it == index_.end()) {
            return false;
        }
        totalCost_ -= it->second->cost;
        items_.erase(it->second);
        index_.erase(it);
        return true;
    }

    std::optional<Value> take(const Key &key)
    {
        auto it = index_.find(key);
        if (it == index_.end()) {
            return std::nullopt;
        }
        Value out = std::move(it->second->value);
        totalCost_ -= it->second->cost;
        items_.erase(it->second);
        index_.erase(it);
        return out;
    }

private:
    struct Entry {
        Key key;
        Value value;
        size_t cost = 1;
    };

    void trim()
    {
        while (totalCost_ > maxCost_ && !items_.empty()) {
            auto &back = items_.back();
            totalCost_ -= back.cost;
            index_.erase(back.key);
            items_.pop_back();
        }
    }

    size_t maxCost_ = 100;
    size_t totalCost_ = 0;
    std::list<Entry> items_;
    std::unordered_map<Key, typename std::list<Entry>::iterator, Hash, KeyEqual> index_;
};

} // namespace muzaiten::native
