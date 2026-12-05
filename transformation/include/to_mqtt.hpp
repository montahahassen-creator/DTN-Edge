
#pragma once

#include <cstdint>
#include <string>


std::string transformer_vers_mqtt(const std::string& payload,
                                  const std::string& topic,
                                  uint16_t packet_id);
