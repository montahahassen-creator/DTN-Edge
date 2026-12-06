#pragma once

#include "dtn_edge/message.hpp"

#include <memory>
#include <string>
#include <vector>

// Interface commune a tous les transports montants (HTTP, MQTT, TCP).
// Chaque transport tente d'envoyer un message et confirme sa livraison
// uniquement apres reception d'un ACK du serveur.
class ITransport {
public:
    virtual ~ITransport() = default;

    // Nom court du transport ("http", "mqtt", "tcp"), utilise dans les logs.
    virtual const char* name() const noexcept = 0;

    // Retourne true si le serveur a confirme la reception du message.
    virtual bool send_and_wait_ack(const Message& message) = 0;
};

// Essaie les transports dans l'ordre de priorite et s'arrete au premier
// qui confirme la livraison. Sert de politique de repli ("fallback").
class TransportManager {
public:
    void add(std::shared_ptr<ITransport> transport);

    bool empty() const noexcept;

    // Retourne le nom du transport qui a reussi, ou une chaine vide si
    // tous les transports ont echoue.
    std::string send(const Message& message);

private:
    std::vector<std::shared_ptr<ITransport>> transports_;
};
