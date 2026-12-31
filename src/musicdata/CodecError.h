#pragma once

#include <stdexcept>
#include <string>

namespace muzaiten::musicdata {

// The diagnostic names the violated wire rule or the local refusal.
class CodecError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// A file could not be written. The message tells the person what is left on the drive.
class OutputError : public CodecError {
public:
    OutputError(const char *rule, std::string text) : CodecError(rule), message(std::move(text)) {}

    std::string message;
};

}
