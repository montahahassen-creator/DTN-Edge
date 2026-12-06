#include "dtn_edge/storage.hpp"
#include <filesystem> // Pour créer automatiquement les dossiers parents
#include <stdexcept>  // Pour lever std::runtime_error en cas d'échec d'ouverture

namespace {

// sqlite3_column_text() renvoie nullptr pour NULL : ne jamais construire une
// std::string depuis nullptr.
std::string column_text(sqlite3_stmt* st, int index) {
    const unsigned char* value = sqlite3_column_text(st, index);
    return value == nullptr
        ? std::string{}
        : std::string(reinterpret_cast<const char*>(value));
}

} // namespace

// --- CONSTRUCTEUR : Création du dossier, de la base et de la table ---
Storage::Storage(const std::string& path) {
    // 1. Vérifie le chemin parent (ex: "/var/lib/dtn-edge") et le crée s'il n'existe pas
    std::filesystem::path p(path);
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path());
    }

    // 2. Ouvre le fichier de base de données SQLite (le crée automatiquement s'il est absent)
    if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) {
        throw std::runtime_error("SQLite open failed");
    }

    // 3. Active le mode WAL (Write-Ahead Logging) pour améliorer la concurrence et protéger contre les coupures de courant
    exec("PRAGMA journal_mode=WAL;");

    // 3b. Attend quelques secondes si un outil externe (report.py, requeue.py)
    //     tient brièvement la base, au lieu d'échouer immédiatement.
    exec("PRAGMA busy_timeout=5000;");

    // 4. Crée la table 'messages' si elle n'existe pas encore
    exec(
        "CREATE TABLE IF NOT EXISTS messages ("
        "id TEXT PRIMARY KEY,"                    // Identifiant unique (clé primaire)
        "created_at TEXT NOT NULL,"               // Date de création
        "payload TEXT NOT NULL,"                  // Contenu du message
        "priority INTEGER NOT NULL,"              // Niveau de priorité
        "status TEXT NOT NULL,"                   // PENDING, SENT, DELIVERED ou FAILED
        "retry_count INTEGER NOT NULL DEFAULT 0," // Compteur d'échecs (initialisé à 0)
        "last_error TEXT DEFAULT '')"             // Description de la dernière erreur réseau
    );

    // 5. Accelere la recuperation des messages en attente (filtre + tri).
    exec(
        "CREATE INDEX IF NOT EXISTS idx_messages_pending "
        "ON messages(status, priority DESC, retry_count ASC, created_at ASC);"
    );
}

// --- DESTRUCTEUR : Fermeture propre ---
Storage::~Storage() {
    if (db_) {
        sqlite3_close(db_); // Ferme le fichier .db et libère les ressources SQLite
    }
}

// --- MÉTHODE INTERNE : Exécuter une commande SQL sans résultat attendu ---
bool Storage::exec(const char* sql) {
    char* err = nullptr;
    int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        if (err) sqlite3_free(err); // Libère la mémoire allouée par SQLite pour le message d'erreur
        return false;
    }
    return true;
}

// --- 1. INSERT : Sauvegarder un nouveau message ---
bool Storage::insert(const Message& m) {
    std::lock_guard<std::mutex> lock(mtx_); // Verrouillage pour l'accès multi-thread

    // Requête préparée avec des paramètres '?' pour éviter les injections SQL
    const char* sql =
        "INSERT INTO messages(id, created_at, payload, priority, status, retry_count) "
        "VALUES(?, ?, ?, ?, ?, ?)";

    sqlite3_stmt* st = nullptr;
    // Compilation de la requête SQL
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return false;
    }

    // Liaison des valeurs aux paramètres '?' (l'indexation commence à 1 en SQLite)
    sqlite3_bind_text(st, 1, m.id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, m.created_at.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, m.payload.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 4, m.priority);
    sqlite3_bind_text(st, 5, m.status.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 6, m.retry_count);

    // Exécution de l'insertion
    bool ok = (sqlite3_step(st) == SQLITE_DONE);

    // Libération de la requête préparée (obligatoire pour éviter les fuites mémoire)
    sqlite3_finalize(st);
    return ok;
}

// --- 1b. INSERT_UNIQUE : insertion idempotente (protocole v2) ---
InsertOutcome Storage::insert_unique(const Message& m) {
    std::lock_guard<std::mutex> lock(mtx_);

    const char* sql =
        "INSERT OR IGNORE INTO messages"
        "(id, created_at, payload, priority, status, retry_count) "
        "VALUES(?, ?, ?, ?, ?, ?)";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return InsertOutcome::Error;
    }

    sqlite3_bind_text(st, 1, m.id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, m.created_at.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, m.payload.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 4, m.priority);
    sqlite3_bind_text(st, 5, m.status.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 6, m.retry_count);

    const bool done = (sqlite3_step(st) == SQLITE_DONE);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(st);

    if (!done) {
        return InsertOutcome::Error;
    }
    return changes > 0 ? InsertOutcome::Inserted : InsertOutcome::Duplicate;
}

// --- 2. PENDING : Récupérer les messages en attente par ordre de priorité ---
std::vector<Message> Storage::pending(int limit) {
    std::lock_guard<std::mutex> lock(mtx_); // Verrouillage pour l'accès multi-thread
    std::vector<Message> out;

    // Sélectionne uniquement les messages 'PENDING', triés par priorité
    // décroissante, puis par nombre de tentatives croissant (anti-famine),
    // puis par date croissante.
    const char* sql =
        "SELECT id, created_at, payload, priority, status, retry_count "
        "FROM messages "
        "WHERE status='PENDING' "
        "ORDER BY priority DESC, retry_count ASC, created_at ASC "
        "LIMIT ?";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return out;
    }

    sqlite3_bind_int(st, 1, limit); // Définit le nombre maximal de messages à retourner

    // Parcourt chaque ligne retournée par la requête
    while (sqlite3_step(st) == SQLITE_ROW) {
        Message m;
        // Extraction des colonnes (l'indexation commence à 0 en lecture)
        m.id          = column_text(st, 0);
        m.created_at  = column_text(st, 1);
        m.payload     = column_text(st, 2);
        m.priority    = sqlite3_column_int(st, 3);
        m.status      = column_text(st, 4);
        m.retry_count = sqlite3_column_int(st, 5);
        out.push_back(std::move(m));
    }

    sqlite3_finalize(st);
    return out;
}

// --- 2b. GET : Récupérer un message par son identifiant ---
bool Storage::get(const std::string& id, Message& out) {
    std::lock_guard<std::mutex> lock(mtx_);

    const char* sql =
        "SELECT id, created_at, payload, priority, status, retry_count, last_error "
        "FROM messages WHERE id=?";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return false;
    }

    sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    const bool found = (sqlite3_step(st) == SQLITE_ROW);

    if (found) {
        out.id          = column_text(st, 0);
        out.created_at  = column_text(st, 1);
        out.payload     = column_text(st, 2);
        out.priority    = sqlite3_column_int(st, 3);
        out.status      = column_text(st, 4);
        out.retry_count = sqlite3_column_int(st, 5);
        out.last_error  = column_text(st, 6);
    }

    sqlite3_finalize(st);
    return found;
}

// --- 3. MARK_SENT : Confirmer l'envoi après réception de l'ACK ---
bool Storage::mark_sent(const std::string& id) {
    std::lock_guard<std::mutex> lock(mtx_);

    const char* sql = "UPDATE messages SET status='SENT' WHERE id=?";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return false;
    }

    sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = (sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
    return ok;
}

// --- 3b. ACKNOWLEDGE : ACK applicatif de bout en bout (SENT -> DELIVERED) ---
AckOutcome Storage::acknowledge(const std::string& id) {
    std::lock_guard<std::mutex> lock(mtx_);

    // 1. Lire l'état courant pour distinguer "inconnu", "pas encore SENT"
    //    et "déjà DELIVERED" (ACK idempotent).
    const char* select_sql = "SELECT status FROM messages WHERE id=?";
    sqlite3_stmt* select = nullptr;
    if (sqlite3_prepare_v2(db_, select_sql, -1, &select, nullptr) != SQLITE_OK) {
        return AckOutcome::Error;
    }

    sqlite3_bind_text(select, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    const bool found = (sqlite3_step(select) == SQLITE_ROW);
    const std::string status = found ? column_text(select, 0) : std::string{};
    sqlite3_finalize(select);

    if (!found) {
        return AckOutcome::NotFound;
    }
    if (status == "DELIVERED") {
        return AckOutcome::AlreadyDelivered;
    }
    if (status != "SENT") {
        return AckOutcome::NotSent;
    }

    // 2. Transition atomique : seul un message SENT peut devenir DELIVERED.
    const char* update_sql =
        "UPDATE messages SET status='DELIVERED', last_error='' "
        "WHERE id=? AND status='SENT'";

    sqlite3_stmt* update = nullptr;
    if (sqlite3_prepare_v2(db_, update_sql, -1, &update, nullptr) != SQLITE_OK) {
        return AckOutcome::Error;
    }

    sqlite3_bind_text(update, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    const bool done = (sqlite3_step(update) == SQLITE_DONE);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(update);

    if (!done) {
        return AckOutcome::Error;
    }
    return changes > 0 ? AckOutcome::Delivered : AckOutcome::NotSent;
}

// --- 4. MARK_RETRY : Enregistrer un échec d'envoi (réseau indisponible) ---
bool Storage::mark_retry(const std::string& id, const std::string& error) {
    std::lock_guard<std::mutex> lock(mtx_);

    // Le statut reste 'PENDING', on incrémente retry_count et on sauvegarde le message d'erreur
    const char* sql =
        "UPDATE messages "
        "SET retry_count = retry_count + 1, last_error = ? "
        "WHERE id = ?";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return false;
    }

    sqlite3_bind_text(st, 1, error.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, id.c_str(), -1, SQLITE_TRANSIENT);

    bool ok = (sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
    return ok;
}

// --- 5. MARK_FAILED : abandon apres le nombre maximal de tentatives ---
bool Storage::mark_failed(const std::string& id, const std::string& error) {
    std::lock_guard<std::mutex> lock(mtx_);

    const char* sql =
        "UPDATE messages "
        "SET status='FAILED', retry_count = retry_count + 1, last_error = ? "
        "WHERE id = ?";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return false;
    }

    sqlite3_bind_text(st, 1, error.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, id.c_str(), -1, SQLITE_TRANSIENT);

    bool ok = (sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
    return ok;
}

// --- 5b. PRUNE : purge des messages terminaux anciens ---------------------
PruneResult Storage::prune(long long success_age_seconds,
                           long long failed_age_seconds,
                           bool vacuum) {
    std::lock_guard<std::mutex> lock(mtx_);

    PruneResult out;

    // Supprime les messages d'un statut donné dont created_at (UTC ISO 8601)
    // est antérieur à maintenant - age. Les messages PENDING ne sont jamais
    // concernés : ils représentent le travail encore à livrer.
    auto delete_older = [&](const char* status, long long age_seconds) -> long long {
        if (age_seconds <= 0) {
            return 0;
        }

        const char* sql =
            "DELETE FROM messages "
            "WHERE status=? "
            "AND created_at < strftime('%Y-%m-%dT%H:%M:%SZ','now',?)";

        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
            out.ok = false;
            return 0;
        }

        const std::string modifier = "-" + std::to_string(age_seconds) + " seconds";
        sqlite3_bind_text(st, 1, status, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, modifier.c_str(), -1, SQLITE_TRANSIENT);

        const bool done = (sqlite3_step(st) == SQLITE_DONE);
        const long long changes = done ? sqlite3_changes(db_) : 0;
        sqlite3_finalize(st);

        if (!done) {
            out.ok = false;
        }
        return changes;
    };

    out.sent      = delete_older("SENT", success_age_seconds);
    out.delivered = delete_older("DELIVERED", success_age_seconds);
    out.failed    = delete_older("FAILED", failed_age_seconds);
    out.deleted   = out.sent + out.delivered + out.failed;

    if (vacuum) {
        out.vacuumed = exec("VACUUM;");
        if (!out.vacuumed) {
            out.ok = false;
        }
    }

    return out;
}

// --- 6. STATS : compteurs agrégés pour les métriques et l'évaluation ---
StorageStats Storage::stats() {
    std::lock_guard<std::mutex> lock(mtx_);

    StorageStats out;

    const char* sql =
        "SELECT COUNT(*), "
        "       COALESCE(SUM(status='PENDING'), 0), "
        "       COALESCE(SUM(status='SENT'), 0), "
        "       COALESCE(SUM(status='DELIVERED'), 0), "
        "       COALESCE(SUM(status='FAILED'), 0), "
        "       COALESCE(SUM(retry_count), 0) "
        "FROM messages";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return out;
    }

    if (sqlite3_step(st) == SQLITE_ROW) {
        out.total     = sqlite3_column_int64(st, 0);
        out.pending   = sqlite3_column_int64(st, 1);
        out.sent      = sqlite3_column_int64(st, 2);
        out.delivered = sqlite3_column_int64(st, 3);
        out.failed    = sqlite3_column_int64(st, 4);
        out.retries   = sqlite3_column_int64(st, 5);
    }

    sqlite3_finalize(st);
    return out;
}

// --- 7. HEALTH : vérifie que la base répond encore ---
bool Storage::healthy() {
    std::lock_guard<std::mutex> lock(mtx_);
    return db_ != nullptr && exec("SELECT 1;");
}