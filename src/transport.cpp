#include "dtn_edge/transport.hpp"

#include <iostream>
#include <utility>

void TransportManager::add(std::shared_ptr<ITransport> transport)
{
    if (transport) {
        transports_.push_back(std::move(transport));
    }
}

bool TransportManager::empty() const noexcept
{
    return transports_.empty();
}

std::string TransportManager::send(const Message& message)
{
    for (const auto& transport : transports_) {
        std::cout << "Tentative via " << transport->name()
                  << " pour le message " << message.id << std::endl;

        if (transport->send_and_wait_ack(message)) {
            return transport->name();
        }

        std::cout << "Echec via " << transport->name()
                  << ", repli sur le transport suivant" << std::endl;
    }

    return std::string{};
}
