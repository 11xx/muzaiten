#pragma once

#include <stdexcept>

namespace muzaiten::musicdata {

// The diagnostic names the violated wire rule or the local refusal.
class CodecError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

}
