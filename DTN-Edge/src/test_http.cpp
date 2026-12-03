#include "http_manager.hpp"
#include "message_manager.hpp"
#include <iostream>

int main() {
    MessageManager msg_mgr;
    Message test_msg = msg_mgr.create("Test unitaire HTTP DTN-Edge", 1);

    std::cout << "Envoi du message ID : " << test_msg.id << "\n";

    HttpManager http("127.0.0.1", 8000, "/messages", 3);
    bool success = http.send_and_wait_ack(test_msg);

    if (success) {
        std::cout << "TEST ACK HTTP: REUSSI !\n";
        return 0;
    } else {
        std::cerr << "TEST ACK HTTP: ECHEC !\n";
        return 1;
    }
}