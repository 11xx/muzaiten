#pragma once

#include "native/JsonFwd.h"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace muzaiten::native {

inline constexpr size_t kDefaultMaxJsonBytes = 32 * 1024 * 1024;
inline constexpr size_t kDefaultMaxJsonDepth = 1024;

// Owning JSON value class. Objects store members sorted lexicographically by
// UTF-8 key byte order for deterministic serialization and hashing.
class Json {
public:
    using Array = std::vector<Json>;
    using Member = std::pair<std::string, Json>;
    using Object = std::vector<Member>;

    using Storage = std::variant<
        std::nullptr_t,
        bool,
        std::int64_t,
        std::uint64_t,
        double,
        std::string,
        Array,
        Object
    >;

    struct InitEntry;

    template <bool IsConst>
    class Iterator {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using difference_type = std::ptrdiff_t;
        using value_type = Json;
        using pointer = std::conditional_t<IsConst, const Json *, Json *>;
        using reference = std::conditional_t<IsConst, const Json &, Json &>;

        enum class Kind : std::uint8_t { Empty, Array, Object, Scalar };

        Iterator() noexcept = default;

        template <bool OtherConst>
            requires (IsConst && !OtherConst)
        Iterator(const Iterator<OtherConst> &other) noexcept
            : kind_(static_cast<Kind>(other.kind_))
        {
            if (kind_ == Kind::Object) {
                member_ = other.member_;
            } else {
                elem_ = other.elem_;
            }
        }

        reference operator*() const noexcept
        {
            return kind_ == Kind::Object ? member_->second : *elem_;
        }

        pointer operator->() const noexcept
        {
            return kind_ == Kind::Object ? &member_->second : elem_;
        }

        reference operator[](difference_type n) const noexcept
        {
            return *(*this + n);
        }

        [[nodiscard]] const std::string &key() const noexcept
        {
            return member_->first;
        }

        [[nodiscard]] reference value() const noexcept
        {
            return **this;
        }

        Iterator &operator++() noexcept
        {
            if (kind_ == Kind::Object) {
                ++member_;
            } else if (kind_ != Kind::Empty) {
                ++elem_;
            }
            return *this;
        }

        Iterator operator++(int) noexcept
        {
            Iterator tmp = *this;
            ++(*this);
            return tmp;
        }

        Iterator &operator--() noexcept
        {
            if (kind_ == Kind::Object) {
                --member_;
            } else if (kind_ != Kind::Empty) {
                --elem_;
            }
            return *this;
        }

        Iterator operator--(int) noexcept
        {
            Iterator tmp = *this;
            --(*this);
            return tmp;
        }

        Iterator &operator+=(difference_type n) noexcept
        {
            if (kind_ == Kind::Object) {
                member_ += n;
            } else if (kind_ != Kind::Empty) {
                elem_ += n;
            }
            return *this;
        }

        Iterator &operator-=(difference_type n) noexcept
        {
            return *this += -n;
        }

        friend Iterator operator+(Iterator it, difference_type n) noexcept
        {
            it += n;
            return it;
        }

        friend Iterator operator+(difference_type n, Iterator it) noexcept
        {
            it += n;
            return it;
        }

        friend Iterator operator-(Iterator it, difference_type n) noexcept
        {
            it -= n;
            return it;
        }

        friend difference_type operator-(const Iterator &a, const Iterator &b) noexcept
        {
            if (a.kind_ == Kind::Object) {
                return a.member_ - b.member_;
            }
            if (a.kind_ == Kind::Empty) {
                return 0;
            }
            return a.elem_ - b.elem_;
        }

        friend bool operator==(const Iterator &a, const Iterator &b) noexcept
        {
            if (a.kind_ != b.kind_) {
                return false;
            }
            if (a.kind_ == Kind::Empty) {
                return true;
            }
            return a.kind_ == Kind::Object ? (a.member_ == b.member_) : (a.elem_ == b.elem_);
        }

        friend auto operator<=>(const Iterator &a, const Iterator &b) noexcept
        {
            if (a.kind_ == Kind::Object) {
                return a.member_ <=> b.member_;
            }
            return a.elem_ <=> b.elem_;
        }

    private:
        friend class Json;
        template <bool>
        friend class Iterator;

        using MemberPtr = std::conditional_t<IsConst, const Member *, Member *>;

        explicit Iterator(Kind k, pointer p) noexcept : kind_(k), elem_(p) {}
        explicit Iterator(MemberPtr m) noexcept : kind_(Kind::Object), member_(m) {}

        Kind kind_ = Kind::Empty;
        union {
            pointer elem_ = nullptr;
            MemberPtr member_;
        };
    };

    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;

    template <bool IsConst>
    class ItemsView {
    public:
        using MemberPtr = std::conditional_t<IsConst, const Member *, Member *>;
        using MemberRef = std::conditional_t<IsConst, const Member &, Member &>;
        using ValueRef = std::conditional_t<IsConst, const Json &, Json &>;

        class ItemIterator {
        public:
            using iterator_category = std::random_access_iterator_tag;
            using difference_type = std::ptrdiff_t;
            using value_type = Member;
            using pointer = MemberPtr;
            using reference = MemberRef;

            explicit ItemIterator(MemberPtr p = nullptr) noexcept : ptr_(p) {}

            reference operator*() const noexcept { return *ptr_; }
            pointer operator->() const noexcept { return ptr_; }
            [[nodiscard]] const std::string &key() const noexcept { return ptr_->first; }
            [[nodiscard]] ValueRef value() const noexcept { return ptr_->second; }

            ItemIterator &operator++() noexcept { ++ptr_; return *this; }
            ItemIterator operator++(int) noexcept { auto t = *this; ++ptr_; return t; }
            ItemIterator &operator--() noexcept { --ptr_; return *this; }
            ItemIterator operator--(int) noexcept { auto t = *this; --ptr_; return t; }
            ItemIterator &operator+=(difference_type n) noexcept { ptr_ += n; return *this; }
            ItemIterator &operator-=(difference_type n) noexcept { ptr_ -= n; return *this; }
            friend ItemIterator operator+(ItemIterator it, difference_type n) noexcept { it += n; return it; }
            friend ItemIterator operator-(ItemIterator it, difference_type n) noexcept { it -= n; return it; }
            friend difference_type operator-(const ItemIterator &a, const ItemIterator &b) noexcept { return a.ptr_ - b.ptr_; }
            friend bool operator==(const ItemIterator &a, const ItemIterator &b) noexcept = default;
            friend auto operator<=>(const ItemIterator &a, const ItemIterator &b) noexcept = default;

        private:
            MemberPtr ptr_ = nullptr;
        };

        ItemsView(MemberPtr b, MemberPtr e) noexcept : begin_(b), end_(e) {}
        [[nodiscard]] ItemIterator begin() const noexcept { return ItemIterator(begin_); }
        [[nodiscard]] ItemIterator end() const noexcept { return ItemIterator(end_); }

    private:
        MemberPtr begin_ = nullptr;
        MemberPtr end_ = nullptr;
    };

    // Constructors, destructor, and assignment (all out-of-line in Json.cpp).
    Json() noexcept;
    Json(std::nullptr_t) noexcept;
    Json(bool value) noexcept;
    Json(std::int64_t value) noexcept;
    Json(std::uint64_t value) noexcept;

    template <std::signed_integral T>
        requires (!std::same_as<T, char> && !std::same_as<T, std::int64_t>)
    Json(T value) noexcept
        : Json(static_cast<std::int64_t>(value))
    {}

    template <std::unsigned_integral T>
        requires (!std::same_as<T, bool> && !std::same_as<T, char> && !std::same_as<T, std::uint64_t>)
    Json(T value) noexcept
        : Json(static_cast<std::uint64_t>(value))
    {}

    Json(double value) noexcept;
    Json(const char *value);
    Json(std::string value) noexcept;
    Json(std::string_view value);
    Json(Array value) noexcept;
    Json(Object value);
    Json(const std::vector<std::string> &values);
    Json(std::initializer_list<InitEntry> members);

    Json(const Json &other);
    Json(Json &&other) noexcept;
    Json &operator=(const Json &other);
    Json &operator=(Json &&other) noexcept;
    ~Json() noexcept;

    [[nodiscard]] static Json object();
    [[nodiscard]] static Json object(std::initializer_list<InitEntry> members);
    [[nodiscard]] static Json array();
    [[nodiscard]] static Json array(std::initializer_list<Json> elements);

    // Type predicates.
    [[nodiscard]] bool is_null() const noexcept;
    [[nodiscard]] bool is_boolean() const noexcept;
    [[nodiscard]] bool is_number() const noexcept;
    [[nodiscard]] bool is_number_integer() const noexcept;
    [[nodiscard]] bool is_number_unsigned() const noexcept;
    [[nodiscard]] bool is_number_float() const noexcept;
    [[nodiscard]] bool is_string() const noexcept;
    [[nodiscard]] bool is_array() const noexcept;
    [[nodiscard]] bool is_object() const noexcept;
    [[nodiscard]] bool is_primitive() const noexcept;
    [[nodiscard]] bool is_structured() const noexcept;

    // Container properties.
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] bool empty() const noexcept;
    void clear() noexcept;
    void reserve(std::size_t capacity);

    // Indexing and lookup.
    Json &operator[](std::size_t index);
    const Json &operator[](std::size_t index) const;
    Json &operator[](std::string_view key);
    const Json &operator[](std::string_view key) const;

    Json &at(std::size_t index);
    const Json &at(std::size_t index) const;
    Json &at(std::string_view key);
    const Json &at(std::string_view key) const;

    [[nodiscard]] bool contains(std::string_view key) const noexcept;
    [[nodiscard]] iterator find(std::string_view key) noexcept;
    [[nodiscard]] const_iterator find(std::string_view key) const noexcept;

    std::size_t erase(std::string_view key);
    iterator erase(const_iterator pos);
    iterator erase(const_iterator first, const_iterator last);
    [[nodiscard]] std::optional<Json> extract(std::string_view key);

    // Array modifiers.
    void push_back(const Json &value);
    void push_back(Json &&value);
    template <typename... Args>
    Json &emplace_back(Args &&...args)
    {
        return emplaceBackValue(Json(std::forward<Args>(args)...));
    }
    iterator insert(const_iterator pos, const Json &value);
    iterator insert(const_iterator pos, Json &&value);
    Json &front();
    const Json &front() const;
    Json &back();
    const Json &back() const;

    // Typed accessors (out-of-line core methods + thin template dispatch).
    [[nodiscard]] bool asBool() const;
    [[nodiscard]] std::int64_t asInt64() const;
    [[nodiscard]] std::uint64_t asUint64() const;
    [[nodiscard]] double asDouble() const;
    [[nodiscard]] const std::string &asString() const;
    [[nodiscard]] std::string &asString();
    [[nodiscard]] const Array &asArray() const;
    [[nodiscard]] Array &asArray();
    [[nodiscard]] const Object &asObject() const;
    [[nodiscard]] Object &asObject();

    template <typename T>
    [[nodiscard]] T get() const
    {
        if constexpr (std::same_as<T, bool>) {
            return asBool();
        } else if constexpr (std::signed_integral<T>) {
            return static_cast<T>(asInt64());
        } else if constexpr (std::unsigned_integral<T>) {
            return static_cast<T>(asUint64());
        } else if constexpr (std::floating_point<T>) {
            return static_cast<T>(asDouble());
        } else if constexpr (std::same_as<T, std::string>) {
            return asString();
        } else if constexpr (std::same_as<T, std::string_view>) {
            return std::string_view(asString());
        } else if constexpr (std::same_as<T, Array>) {
            return asArray();
        } else if constexpr (std::same_as<T, Object>) {
            return asObject();
        } else {
            static_assert(!sizeof(T), "Unsupported Json::get<T>() type");
        }
    }

    template <typename T>
    [[nodiscard]] T get_ref() const
    {
        if constexpr (std::same_as<T, const std::string &>) {
            return asString();
        } else if constexpr (std::same_as<T, const Array &>) {
            return asArray();
        } else if constexpr (std::same_as<T, const Object &>) {
            return asObject();
        } else {
            static_assert(!sizeof(T), "Unsupported const Json::get_ref<T>() type");
        }
    }

    template <typename T>
    [[nodiscard]] T get_ref()
    {
        if constexpr (std::same_as<T, std::string &>) {
            return asString();
        } else if constexpr (std::same_as<T, const std::string &>) {
            return asString();
        } else if constexpr (std::same_as<T, Array &>) {
            return asArray();
        } else if constexpr (std::same_as<T, const Array &>) {
            return asArray();
        } else if constexpr (std::same_as<T, Object &>) {
            return asObject();
        } else if constexpr (std::same_as<T, const Object &>) {
            return asObject();
        } else {
            static_assert(!sizeof(T), "Unsupported Json::get_ref<T>() type");
        }
    }

    template <typename T>
    [[nodiscard]] T value(std::string_view key, const T &defaultValue) const
    {
        if (const Json *found = findPtr(key); found != nullptr) {
            return found->get<T>();
        }
        return defaultValue;
    }

    [[nodiscard]] std::string value(std::string_view key, const char *defaultValue) const;

    // Iteration.
    [[nodiscard]] iterator begin() noexcept;
    [[nodiscard]] iterator end() noexcept;
    [[nodiscard]] const_iterator begin() const noexcept;
    [[nodiscard]] const_iterator end() const noexcept;
    [[nodiscard]] const_iterator cbegin() const noexcept { return begin(); }
    [[nodiscard]] const_iterator cend() const noexcept { return end(); }

    [[nodiscard]] ItemsView<false> items() noexcept;
    [[nodiscard]] ItemsView<true> items() const noexcept;

    // Canonical deterministic serialization. Invalid UTF-8 is replaced with U+FFFD;
    // non-finite floats serialize as null.
    [[nodiscard]] std::string dump(int indent = -1) const;

    void swap(Json &other) noexcept;
    friend bool operator==(const Json &lhs, const Json &rhs) noexcept;

private:
    friend class JsonWriter;
    friend std::optional<int64_t> getInt64(const Json &value) noexcept;
    friend const Json *findField(const Json &obj, std::string_view key) noexcept;
    friend std::expected<Json, std::string> parseJson(
        std::string_view input,
        size_t maxBytes,
        size_t maxDepth) noexcept;

    struct SortedObjectTag {};
    Json(SortedObjectTag, Object sorted) noexcept;
    static Json fromSortedObject(Object sorted) noexcept;

    [[nodiscard]] const Json *findPtr(std::string_view key) const noexcept;
    Json &emplaceBackValue(Json &&value);

    Storage value_;
};

struct Json::InitEntry {
    std::string key;
    Json value;

    InitEntry(const char *k, Json v);
    InitEntry(std::string k, Json v);
    InitEntry(std::string_view k, Json v);
};

// Append-only UTF-8 JSON serializer matching canonical Json::dump() formatting.
class JsonWriter {
public:
    explicit JsonWriter(int indent = -1);

    void reserve(std::size_t bytes);
    void clear();

    void writeNull();
    void writeBool(bool value);
    void writeInt(std::int64_t value);
    void writeUint(std::uint64_t value);
    void writeDouble(double value);
    void writeString(std::string_view value);
    void writeValue(const Json &value);

    void beginObject();
    void writeKey(std::string_view key);
    void endObject();

    void beginArray();
    void endArray();

    void field(std::string_view key, std::nullptr_t);
    void field(std::string_view key, bool value);
    void field(std::string_view key, std::int64_t value);
    void field(std::string_view key, std::uint64_t value);
    void field(std::string_view key, double value);
    void field(std::string_view key, std::string_view value);
    void field(std::string_view key, const Json &value);

    [[nodiscard]] std::string_view view() const noexcept { return buf_; }
    [[nodiscard]] std::string str() const { return buf_; }
    [[nodiscard]] std::string take() &&;

private:
    struct Frame {
        bool isObject = false;
        bool hasElements = false;
        bool expectingValue = false;
    };

    void beforeValue();
    void writeIndent(std::size_t depth);
    void writeEscapedString(std::string_view text);

    std::string buf_;
    std::vector<Frame> stack_;
    int indent_ = -1;
};

namespace detail {

[[nodiscard]] bool jsonDepthWithinLimit(std::string_view input, size_t maxDepth) noexcept;

} // namespace detail

// Parses UTF-8 JSON with hard byte-size and nesting-depth limits. Never throws.
[[nodiscard]] std::expected<Json, std::string> parseJson(
    std::string_view input,
    size_t maxBytes = kDefaultMaxJsonBytes,
    size_t maxDepth = kDefaultMaxJsonDepth) noexcept;

// Serializes JSON deterministically. Invalid UTF-8 sequences are replaced
// rather than throwing.
[[nodiscard]] std::string dumpJson(const Json &value, int indent = -1);

[[nodiscard]] std::string dumpJsonSafe(const Json &value, int indent = -1);

[[nodiscard]] const Json *findField(const Json &obj, std::string_view key) noexcept;

[[nodiscard]] const Json &getValue(const Json &obj, std::string_view key) noexcept;

[[nodiscard]] std::optional<std::string> getString(const Json &value);

[[nodiscard]] std::string getString(
    const Json &obj,
    std::string_view key,
    std::string_view fallback = {});

[[nodiscard]] std::optional<int64_t> getInt64(const Json &value) noexcept;

[[nodiscard]] int64_t getInt64(
    const Json &obj,
    std::string_view key,
    int64_t fallback = 0) noexcept;

[[nodiscard]] std::optional<int> getInt(const Json &value) noexcept;

[[nodiscard]] int getInt(
    const Json &obj,
    std::string_view key,
    int fallback = 0) noexcept;

[[nodiscard]] std::optional<double> getDouble(const Json &value) noexcept;

[[nodiscard]] double getDouble(
    const Json &obj,
    std::string_view key,
    double fallback = 0.0) noexcept;

[[nodiscard]] std::optional<bool> getBool(const Json &value) noexcept;

[[nodiscard]] bool getBool(
    const Json &obj,
    std::string_view key,
    bool fallback = false) noexcept;

[[nodiscard]] const Json *getObject(const Json &obj, std::string_view key) noexcept;

[[nodiscard]] Json getObjectOrEmpty(const Json &obj, std::string_view key);

[[nodiscard]] const Json *getArray(const Json &obj, std::string_view key) noexcept;

[[nodiscard]] Json getArrayOrEmpty(const Json &obj, std::string_view key);

[[nodiscard]] std::expected<Json, std::string> parseJsonObject(
    std::string_view input,
    size_t maxBytes = kDefaultMaxJsonBytes,
    size_t maxDepth = kDefaultMaxJsonDepth) noexcept;

[[nodiscard]] std::expected<Json, std::string> parseJsonArray(
    std::string_view input,
    size_t maxBytes = kDefaultMaxJsonBytes,
    size_t maxDepth = kDefaultMaxJsonDepth) noexcept;

[[nodiscard]] std::vector<std::string> getStringList(const Json &arr);

[[nodiscard]] std::vector<std::string> getStringList(const Json &obj, std::string_view key);

[[nodiscard]] bool hasField(const Json &obj, std::string_view key) noexcept;

[[nodiscard]] std::vector<std::string> objectKeys(const Json &obj);

[[nodiscard]] std::string getStringOr(const Json &value, std::string_view fallback = {});

[[nodiscard]] int getIntOr(const Json &value, int fallback = 0) noexcept;

[[nodiscard]] int64_t getInt64Or(const Json &value, int64_t fallback = 0) noexcept;

[[nodiscard]] double getDoubleOr(const Json &value, double fallback = 0.0) noexcept;

[[nodiscard]] bool getBoolOr(const Json &value, bool fallback = false) noexcept;

[[nodiscard]] Json toJsonStringArray(const std::vector<std::string> &values);

} // namespace muzaiten::native
