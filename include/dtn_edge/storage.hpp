#pragma once

#include "dtn_edge/message.hpp"
#include <sqlite3.h> // Bibliothèque officielle C de SQLite
#include <mutex>     // Pour protéger l'accès concurrent entre plusieurs threads
#include <string>
#include <vector>

// Résultat d'une insertion idempotente.
enum class InsertOutcome {
    Inserted,
    Duplicate, // l'identifiant existe déjà : rien n'a été modifié
    Error,
};

// Résultat d'un ACK applicatif (fin de chaîne, état DELIVERED).
enum class AckOutcome {
    Delivered,       // SENT -> DELIVERED
    AlreadyDelivered, // idempotent : le message était déjà DELIVERED
    NotSent,         // le message n'a pas encore reçu d'ACK transport
    NotFound,        // identifiant inconnu
    Error,
};

// Résultat de la reprise d'un message FAILED.
enum class RequeueOutcome {
    Requeued,  // FAILED -> PENDING
    NotFound,  // identifiant inconnu
    NotFailed, // le message n'était pas FAILED
    Error,
};

// Résultat de la purge des messages terminaux.
struct PruneResult {
    bool ok{true};
    long long deleted{0};
    long long sent{0};
    long long delivered{0};
    long long failed{0};
    bool vacuumed{false};
};

// Compteurs agrégés du spool, exposés par la commande v2 "stats".
struct StorageStats {
    long long total{0};
    long long pending{0};
    long long sent{0};
    long long delivered{0};
    long long failed{0};
    long long retries{0};
};

class Storage {
public:
    // Constructeur : ouvre la base SQLite (et la crée si elle n'existe pas encore)
    explicit Storage(const std::string& path);

    // Destructeur : ferme proprement la connexion SQLite à l'arrêt du programme
    ~Storage();

    // Interdit la copie de l'objet Storage (évite de dupliquer le pointeur SQLite)
    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;

    // 1. Enregistre un nouveau message dans la base de données
    bool insert(const Message& m);

    // 1b. Enregistre un message seulement si son id n'existe pas encore.
    //     Utilisé par le protocole v2 pour rendre les soumissions idempotentes.
    InsertOutcome insert_unique(const Message& m);

    // 2. Récupère les messages PENDING éligibles (next_attempt_at <= now),
    //    triés par priorité décroissante, puis anti-famine, puis date.
    //    next_attempt_at est un horodatage Unix en millisecondes.
    std::vector<Message> pending(int limit = 10);

    // 2b. Récupère un message par identifiant (utilisé par "status").
    bool get(const std::string& id, Message& out);

    // 2c. Millisecondes avant le prochain message PENDING éligible.
    //     Retourne -1 si la file est vide, 0 si un message est déjà éligible.
    int next_due_delay_ms();

    // 3. Met à jour le statut d'un message à "SENT" après réception de l'ACK
    bool mark_sent(const std::string& id);

    // 3b. ACK applicatif de bout en bout : SENT -> DELIVERED.
    //     Refuse un message qui n'a pas encore reçu d'ACK transport.
    AckOutcome acknowledge(const std::string& id);

    // 4. Incrémente le compteur d'échecs et enregistre l'erreur réseau.
    //    La surcharge sans délai programme une nouvelle tentative immédiate.
    bool mark_retry(const std::string& id, const std::string& error);
    bool mark_retry(const std::string& id,
                    const std::string& error,
                    int delay_ms);

    // 5. Marque définitivement un message en échec (plafond de tentatives atteint)
    bool mark_failed(const std::string& id, const std::string& error);

    // 5b. Inspection et reprise des messages FAILED.
    std::vector<Message> failures(int limit = 100);
    RequeueOutcome requeue(const std::string& id);
    long long requeue_all();

    // 5c. Purge les messages terminaux plus anciens que les durées données.
    //     Les messages PENDING ne sont jamais supprimés. `success_age`
    //     s'applique à SENT et DELIVERED, `failed_age` à FAILED. Une durée
    //     nulle ou négative désactive la purge de cette catégorie.
    PruneResult prune(long long success_age_seconds,
                      long long failed_age_seconds,
                      bool vacuum = false);

    // 6. Compteurs agrégés (métriques d'évaluation).
    StorageStats stats();

    // 7. Vérifie que la base répond (commande v2 "health").
    bool healthy();

private:
    sqlite3* db_{nullptr}; // Pointeur vers la connexion SQLite active
    std::mutex mtx_;       // Verrou (mutex) pour garantir la sécurité multi-thread

    // Méthode interne pour exécuter une requête SQL simple (ex: CREATE TABLE)
    bool exec(const char* sql);

    // Migration : ajoute une colonne si une base existante ne l'a pas encore.
    bool ensure_column(const char* name, const char* definition);
    bool column_exists(const char* name);
};
