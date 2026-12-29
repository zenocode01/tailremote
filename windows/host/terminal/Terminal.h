#pragma once

#include <cstdint>
#include <string>

namespace tv::terminal {

struct OutputChunk {
    std::string data;
    uint64_t next = 0;
    bool exited = false;
    int exitCode = 0;
    bool dropped = false;
};

bool createSession(int cols, int rows, std::string& outId, std::string* err, int* httpStatus);
bool writeInput(const std::string& id, const std::string& data, std::string* err, int* httpStatus);
bool resizeSession(const std::string& id, int cols, int rows, std::string* err, int* httpStatus);
bool readOutput(const std::string& id, uint64_t after, OutputChunk& out, std::string* err, int* httpStatus);
bool closeSession(const std::string& id);

} // namespace tv::terminal
