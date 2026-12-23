#pragma once
#include "harness/protocols.hpp"

namespace wh::protocol_detail {

inline Json jsonrpc_result(const Json& id, Json result) {
    Json resp = Json::object();
    resp["jsonrpc"] = "2.0";
    resp["id"]      = id;
    resp["result"]  = std::move(result);
    return resp;
}

inline Json jsonrpc_error(const Json& id, int code, const std::string& message, Json data = Json()) {
    Json err = Json::object();
    err["code"]    = code;
    err["message"] = message;
    if (!data.is_null()) {
        err["data"] = std::move(data);
    }
    Json resp = Json::object();
    resp["jsonrpc"] = "2.0";
    resp["id"]      = id;
    resp["error"]   = std::move(err);
    return resp;
}

inline Json json_string_array(std::initializer_list<const char*> items) {
    Json arr = Json::array();
    for (const char* s : items) arr.push(Json(s));
    return arr;
}

} // namespace wh::protocol_detail
