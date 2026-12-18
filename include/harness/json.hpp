#pragma once
// Lightweight, self-contained C++20 JSON parser & serializer (zero dependencies).

#include <cstddef>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace wh {

class Json {
public:
    enum class Type : uint8_t { Null, Bool, Number, String, Array, Object };

    Type                        type_ = Type::Null;
    bool                        b_    = false;
    double                      num_  = 0.0;
    std::string                 str_;
    std::vector<Json>           arr_;
    std::map<std::string, Json> obj_;

    Json() = default;
    Json(std::nullptr_t) : type_(Type::Null) {}
    Json(bool v) : type_(Type::Bool), b_(v) {}
    Json(int v) : type_(Type::Number), num_(double(v)) {}
    Json(int64_t v) : type_(Type::Number), num_(double(v)) {}
    Json(uint32_t v) : type_(Type::Number), num_(double(v)) {}
    Json(uint64_t v) : type_(Type::Number), num_(double(v)) {}
    Json(double v) : type_(Type::Number), num_(v) {}
    Json(const char* s) : type_(Type::String), str_(s ? s : "") {}
    Json(std::string s) : type_(Type::String), str_(std::move(s)) {}

    static Json array()  { Json j; j.type_ = Type::Array;  return j; }
    static Json object() { Json j; j.type_ = Type::Object; return j; }

    bool is_null()   const { return type_ == Type::Null; }
    bool is_bool()   const { return type_ == Type::Bool; }
    bool is_number() const { return type_ == Type::Number; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array()  const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    bool        as_bool(bool def = false) const { return is_bool() ? b_ : def; }
    double      as_num(double def = 0.0) const { return is_number() ? num_ : def; }
    int64_t     as_int(int64_t def = 0) const { return is_number() ? static_cast<int64_t>(num_) : def; }
    std::string as_str(const std::string& def = "") const { return is_string() ? str_ : def; }
    const std::vector<Json>& as_arr() const { return arr_; }
    const std::map<std::string, Json>& as_obj() const { return obj_; }

    bool has(const std::string& k) const { return is_object() && obj_.find(k) != obj_.end(); }
    const Json& get(const std::string& k) const;
    Json& operator[](const std::string& k) {
        if (type_ != Type::Object) { type_ = Type::Object; obj_.clear(); }
        return obj_[k];
    }
    void push(Json v) {
        if (type_ != Type::Array) { type_ = Type::Array; arr_.clear(); }
        arr_.push_back(std::move(v));
    }

    static std::string escape(const std::string& s);
    std::string dump() const;
    static bool try_parse(const std::string& src, Json& out);
    static Json parse(const std::string& src);

private:
    static void skip_ws(const std::string& s, size_t& p);
    static bool parse_str(const std::string& s, size_t& p, std::string& out);
    static bool parse_val(const std::string& s, size_t& p, Json& out, int depth);
};

} // namespace wh
