// to_mqtt.cpp - Fonction 2 : message de Data Acquisition -> paquet MQTT PUBLISH

#include "to_mqtt.hpp"

#include <stdexcept>

std::string transformer_vers_mqtt(const std::string& payload,
                                  const std::string& topic,
                                  uint16_t packet_id)
{
    
    std::string data = payload;
    if (!data.empty() && data.back() == '\r') {
        data.pop_back();
    }

    
    if (data.empty()) {
        throw std::invalid_argument("MQTT : message vide");
    }
    if (topic.empty() || topic.size() > 0xFFFF) {
        throw std::invalid_argument("MQTT : topic vide ou trop long");
    }
    if (topic.find_first_of("+#") != std::string::npos) {
        throw std::invalid_argument("MQTT : '+' et '#' interdits dans un PUBLISH");
    }
    if (packet_id == 0) {
        throw std::invalid_argument("MQTT : packet_id doit etre entre 1 et 65535");
    }

    // 3. Taille de tout ce qui suit le fixed header :
    //    longueur du topic (2) + topic + packet id (2) + payload
    size_t remaining = 2 + topic.size() + 2 + data.size();
    if (remaining > 268435455u) {
        throw std::invalid_argument("MQTT : message trop grand");
    }

    std::string packet;
    packet.reserve(5 + remaining);

    
    packet += static_cast<char>(0x32);

    
    size_t value = remaining;
    do {
        uint8_t byte = value % 128;
        value /= 128;
        if (value > 0) {
            byte |= 0x80;
        }
        packet += static_cast<char>(byte);
    } while (value > 0);

    
    packet += static_cast<char>((topic.size() >> 8) & 0xFF);
    packet += static_cast<char>(topic.size() & 0xFF);
    packet += topic;

    //    packet id sur 2 octets (big-endian), repris dans le PUBACK
    packet += static_cast<char>((packet_id >> 8) & 0xFF);
    packet += static_cast<char>(packet_id & 0xFF);

    // 6. Payload : le message tel quel
    packet += data;

    return packet;
}
