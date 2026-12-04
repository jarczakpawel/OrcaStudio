#pragma once

#include <boost/log/trivial.hpp>
#include <exception>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>

#include "LogKeys.hpp"

namespace Slic3r {

inline std::string current_exception_message()
{
    const auto error = std::current_exception();
    if (!error)
        return "no exception";
    try {
        std::rethrow_exception(error);
    } catch (const std::exception& e) {
        return e.what();
    } catch (...) {
        return "unknown exception";
    }
}

template <class T>
std::string KV(std::string_view key, const T& value)
{
    const bool sensitive = key == log_key::dev_id || key == log_key::sn || key == log_key::dev_ip ||
        key == log_key::dev_name || key == log_key::uid || key == log_key::access_code ||
        key == log_key::token || key == log_key::password || key == log_key::authkey ||
        key == log_key::ttcode_enc || key == log_key::url || key == log_key::region ||
        key == log_key::model_id;
    if (sensitive)
        return std::string(key) + "=[redacted] ";
    std::ostringstream stream;
    if constexpr (std::is_enum_v<T>)
        stream << static_cast<std::underlying_type_t<T>>(value);
    else
        stream << value;
    return std::string(key) + "=" + stream.str() + " ";
}

}
