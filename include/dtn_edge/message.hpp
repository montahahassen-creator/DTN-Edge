#pragma once

#include <string>

// Structure qui représente un message DTN-Edge
struct Message {

    // Identifiant unique du message
    std::string id;

    // Date et heure de création
    std::string created_at;

    // Données originales reçues de l'application
    std::string payload;

    // Priorité du message (0 par défaut)
    int priority{0};

    // Statut : PENDING, SENT, DELIVERED ou FAILED
    std::string status{"PENDING"};

    // Nombre de tentatives d'envoi échouées
    int retry_count{0};

    // Dernière erreur réseau / raison d'échec (vide si aucune)
    std::string last_error;

    // Horodatage Unix (millisecondes) à partir duquel le message redevient
    // éligible. 0 signifie "immédiatement". Utilisé pour le backoff
    // exponentiel par message.
    long long next_attempt_at{0};

    // Historique des échecs, une ligne "timestamp: raison" par tentative.
    // Conservé pour l'inspection et la reprise des messages FAILED.
    std::string retry_history;

    // Horodatage Unix du passage à un état terminal (SENT, DELIVERED, FAILED).
    // Sert à la rétention. 0 pour les anciennes lignes migrées.
    long long terminal_at{0};

    // Horodatage Unix du passage à FAILED (0 sinon).
    long long failed_at{0};
};
