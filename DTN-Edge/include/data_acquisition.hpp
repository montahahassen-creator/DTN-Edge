#pragma once

#include <functional>
#include <string>

class DataAcquisition {
public:
    DataAcquisition(
        std::string socket_path,
        std::function<bool(const std::string&)> callback
    );

    void run();

private:
    std::string socket_path_;
    std::function<bool(const std::string&)> callback_;
};