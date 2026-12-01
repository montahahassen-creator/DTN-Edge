#include "network_manager.hpp"
#include "message.hpp"

#include <iostream>

int main()
{
    Message message;

    message.id = "123456";
    message.created_at = "2026-12-01T21:00:00Z";
    message.payload = "Test DTN Edge";
    message.priority = 1;

    NetworkManager network("127.0.0.1", 9000, 3);

    bool result = network.send_and_wait_ack(message);

    if (result) {
        std::cout << "TEST ACK TCP : REUSSI !" << std::endl;
        return 0;
    }

    std::cout << "TEST ACK TCP : ECHEC !" << std::endl;
    return 1;
}