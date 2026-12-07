#include "dtn_edge/storage.hpp"
#include "dtn_edge/log.hpp"

#include <chrono>     // Horloge monotone / epoch
#include <filesystem> // Pour créer automatiquement les dossiers parents
#include <sstream>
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

long long now_epoch() {
    return static_cast<long long>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()
        ).count()
    );
}

// Per-message scheduling uses milliseconds so short backoff values configured
// for tests or low-latency links are honoured exactly. Retention timestamps
// stay in whole seconds because they are only compared with day-scale ages.
long long now_ms() {
    return static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()
        ).count()
    );
}

std::string now_iso() {
    std::time_t now = std::time(nullptr);
    std::tm utc{};
    gmtime_r(&now, &utc);
    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return buffer;
}

std::string history_entry(const std::string& error) {
    return now_iso() + ": " + error;
}

} // namespace

// --- CONSTRUCTEUR : Création du dossier, de la base et de la table ---
Storage::Storage(const std::string& path) {
    // 1. Vérifie le chemin parent (ex: "/var/lib/dtn-edge") et le crée s'il n'existe pas
    std::filesystem::path p(path);
    if (p.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
        if (ec) {
            throw std::runtime_error(
                "cannot create spool directory " + p.parent_path().string() +
                ": " + ec.message()
            );
        }
    }

    // 2. Ouvre le fichier de base de données SQLite (le crée automatiquement s'il est absent)
    if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) {
        const std::string detail = db_ != nullptr
            ? sqlite3_errmsg(db_)
            : "unknown SQLite error";
        if (db_ != nullptr) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
        throw std::runtime_error("SQLite open failed for " + path + ": " + detail);
    }

    // 3. Active le mode WAL (Write-Ahead Logging) pour améliorer la concurrence.
    exec("PRAGMA journal_mode=WAL;");

    // 3b. Durabilité : en mode WAL, le défaut SQLite est synchronous=NORMAL,
    //     qui survit à un crash du processus mais peut perdre les dernières
    //     transactions validées lors d'une coupure de courant. La promesse
    //     "persisté avant ACK" exige FULL. Le coût est un fsync par commit,
    //     acceptable pour un spool de messages (débit visé : quelques
    //     centaines de messages/s).
    exec("PRAGMA synchronous=FULL;");

    // 3c. Attend quelques secondes si un outil externe (report.py, requeue.py)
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
        "last_error TEXT NOT NULL DEFAULT '',"    // Dernière erreur réseau
        "next_attempt_at INTEGER NOT NULL DEFAULT 0,"
        "retry_history TEXT NOT NULL DEFAULT '',"
        "terminal_at INTEGER NOT NULL DEFAULT 0,"
        "failed_at INTEGER NOT NULL DEFAULT 0"
        ");"
    );

    // 4b. Migration transparente des bases créées avant l'ajout du scheduling
    //     par message et de l'historique d'échecs.
    ensure_column("next_attempt_at", "INTEGER NOT NULL DEFAULT 0");
    ensure_column("retry_history", "TEXT NOT NULL DEFAULT ''");
    ensure_column("terminal_at", "INTEGER NOT NULL DEFAULT 0");
    ensure_column("failed_at", "INTEGER NOT NULL DEFAULT 0");

    // 5. Accelere la recuperation des messages en attente (filtre + tri).
    exec(
        "CREATE INDEX IF NOT EXISTS idx_messages_pending "
        "ON messages(status, next_attempt_at, priority DESC, retry_count ASC, created_at ASC);"
    );

    // 5b. Accelere la purge des etats terminaux par date terminale.
    exec(
        "CREATE INDEX IF NOT EXISTS idx_messages_terminal "
        "ON messages(status, terminal_at);"
    );
}

// --- DESTRUCTEUR : Fermeture propre ---
Storage::~Storage() {
    if (db_) {
        sqlite3_wal_checkpoint_v2(db_, nullptr, SQLITE_CHECKPOINT_TRUNCATE,
                                  nullptr, nullptr);
        sqlite3_close(db_); // Ferme le fichier .db et libère les ressources SQLite
    }
}

// --- MÉTHODE INTERNE : Exécuter une commande SQL sans résultat attendu ---
bool Storage::exec(const char* sql) {
    char* err = nullptr;
    int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        dtn::Logger::error(
            "storage",
            std::string("SQL failed: ") + (err != nullptr ? err : sqlite3_errmsg(db_))
        );
        if (err) sqlite3_free(err); // Libère la mémoire allouée par SQLite pour le message d'erreur
        return false;
    }
    return true;
}

bool Storage::column_exists(const char* name) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "PRAGMA table_info(messages);", -1, &st, nullptr)
        != SQLITE_OK) {
        return false;
    }

    bool found = false;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (column_text(st, 1) == name) {
            found = true;
            break;
        }
    }
    sqlite3_finalize(st);
    return found;
}

bool Storage::ensure_column(const char* name, const char* definition) {
    if (column_exists(name)) {
        return true;
    }
    const std::string sql =
        std::string("ALTER TABLE messages ADD COLUMN ") + name + " " + definition + ";";
    return exec(sql.c_str());
}

// --- 1. INSERT : Sauvegarder un nouveau message ---
bool Storage::insert(const Message& m) {
    std::lock_guard<std::mutex> lock(mtx_); // Verrouillage pour l'accès multi-thread

    // Requête préparée avec des paramètres '?' pour éviter les injections SQL
    const char* sql =
        "INSERT INTO messages("
        "id, created_at, payload, priority, status, retry_count,"
        "next_attempt_at, retry_history, terminal_at, failed_at) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";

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
    sqlite3_bind_int64(st, 7, m.next_attempt_at);
    sqlite3_bind_text(st, 8, m.retry_history.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 9, m.terminal_at);
    sqlite3_bind_int64(st, 10, m.failed_at);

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
        "INSERT OR IGNORE INTO messages("
        "id, created_at, payload, priority, status, retry_count,"
        "next_attempt_at, retry_history, terminal_at, failed_at) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";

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
    sqlite3_bind_int64(st, 7, m.next_attempt_at);
    sqlite3_bind_text(st, 8, m.retry_history.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 9, m.terminal_at);
    sqlite3_bind_int64(st, 10, m.failed_at);

    const bool done = (sqlite3_step(st) == SQLITE_DONE);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(st);

    if (!done) {
        return InsertOutcome::Error;
    }
    return changes > 0 ? InsertOutcome::Inserted : InsertOutcome::Duplicate;
}

// --- 2. PENDING : Récupérer les messages éligibles par ordre de priorité ---
std::vector<Message> Storage::pending(int limit) {
    std::lock_guard<std::mutex> lock(mtx_); // Verrouillage pour l'accès multi-thread
    std::vector<Message> out;

    // Sélectionne uniquement les messages 'PENDING' dont la prochaine
    // tentative est due, triés par priorité décroissante, puis par nombre de
    // tentatives croissant (anti-famine), puis par date croissante.
    const char* sql =
        "SELECT id, created_at, payload, priority, status, retry_count,"
        "last_error, next_attempt_at, retry_history, terminal_at, failed_at "
        "FROM messages "
        "WHERE status='PENDING' AND next_attempt_at <= ? "
        "ORDER BY priority DESC, retry_count ASC, created_at ASC "
        "LIMIT ?";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return out;
    }

    sqlite3_bind_int64(st, 1, now_ms());
    sqlite3_bind_int(st, 2, limit);

    // Parcourt chaque ligne retournée par la requête
    while (sqlite3_step(st) == SQLITE_ROW) {
        Message m;
        // Extraction des colonnes (l'indexation commence à 0 en lecture)
        m.id             = column_text(st, 0);
        m.created_at     = column_text(st, 1);
        m.payload        = column_text(st, 2);
        m.priority       = sqlite3_column_int(st, 3);
        m.status         = column_text(st, 4);
        m.retry_count    = sqlite3_column_int(st, 5);
        m.last_error     = column_text(st, 6);
        m.next_attempt_at = sqlite3_column_int64(st, 7);
        m.retry_history  = column_text(st, 8);
        m.terminal_at    = sqlite3_column_int64(st, 9);
        m.failed_at      = sqlite3_column_int64(st, 10);
        out.push_back(std::move(m));
    }

    sqlite3_finalize(st);
    return out;
}

// --- 2b. GET : Récupérer un message par son identifiant ---
bool Storage::get(const std::string& id, Message& out) {
    std::lock_guard<std::mutex> lock(mtx_);

    const char* sql =
        "SELECT id, created_at, payload, priority, status, retry_count,"
        "last_error, next_attempt_at, retry_history, terminal_at, failed_at "
        "FROM messages WHERE id=?";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return false;
    }

    sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    const bool found = (sqlite3_step(st) == SQLITE_ROW);

    if (found) {
        out.id             = column_text(st, 0);
        out.created_at     = column_text(st, 1);
        out.payload        = column_text(st, 2);
        out.priority       = sqlite3_column_int(st, 3);
        out.status         = column_text(st, 4);
        out.retry_count    = sqlite3_column_int(st, 5);
        out.last_error     = column_text(st, 6);
        out.next_attempt_at = sqlite3_column_int64(st, 7);
        out.retry_history  = column_text(st, 8);
        out.terminal_at    = sqlite3_column_int64(st, 9);
        out.failed_at      = sqlite3_column_int64(st, 10);
    }

    sqlite3_finalize(st);
    return found;
}

int Storage::next_due_delay_ms() {
    std::lock_guard<std::mutex> lock(mtx_);

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT MIN(next_attempt_at) FROM messages WHERE status='PENDING'",
            -1, &st, nullptr) != SQLITE_OK) {
        return 200;
    }

    int delay = -1;
    if (sqlite3_step(st) == SQLITE_ROW &&
        sqlite3_column_type(st, 0) != SQLITE_NULL) {
        const long long due = sqlite3_column_int64(st, 0);
        const long long now = now_ms();
        if (due <= now) {
            delay = 0;
        }
        else {
            const long long ahead = due - now;
            delay = ahead > 86400000LL
                ? 86400000
                : static_cast<int>(ahead);
        }
    }

    sqlite3_finalize(st);
    return delay;
}

// --- 3. MARK_SENT : Confirmer l'envoi après réception de l'ACK ---
bool Storage::mark_sent(const std::string& id) {
    std::lock_guard<std::mutex> lock(mtx_);

    // Transition conditionnelle : seul un message encore PENDING peut passer
    // à SENT. Sans le filtre de statut, un ACK tardif pourrait écraser un
    // message déjà FAILED ou DELIVERED.
    const char* sql =
        "UPDATE messages "
        "SET status='SENT', next_attempt_at=0, terminal_at=? "
        "WHERE id=? AND status='PENDING'";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return false;
    }

    sqlite3_bind_int64(st, 1, now_epoch());
    sqlite3_bind_text(st, 2, id.c_str(), -1, SQLITE_TRANSIENT);
    const bool done = (sqlite3_step(st) == SQLITE_DONE);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(st);
    return done && changes > 0;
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
        "UPDATE messages SET status='DELIVERED', last_error='', "
        "terminal_at=?, next_attempt_at=0 "
        "WHERE id=? AND status='SENT'";

    sqlite3_stmt* update = nullptr;
    if (sqlite3_prepare_v2(db_, update_sql, -1, &update, nullptr) != SQLITE_OK) {
        return AckOutcome::Error;
    }

    sqlite3_bind_int64(update, 1, now_epoch());
    sqlite3_bind_text(update, 2, id.c_str(), -1, SQLITE_TRANSIENT);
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
    return mark_retry(id, error, 0);
}

bool Storage::mark_retry(const std::string& id,
                         const std::string& error,
                         int delay_ms) {
    std::lock_guard<std::mutex> lock(mtx_);

    // Le statut reste 'PENDING', on incrémente retry_count, on programme la
    // prochaine tentative et on conserve l'historique des erreurs. Le filtre
    // de statut évite de modifier un message qui aurait déjà atteint un état
    // terminal entre-temps.
    const char* sql =
        "UPDATE messages "
        "SET retry_count = retry_count + 1, "
        "    last_error = ?, "
        "    next_attempt_at = ?, "
        "    retry_history = CASE WHEN retry_history = '' THEN ? "
        "                         ELSE retry_history || char(10) || ? END "
        "WHERE id = ? AND status = 'PENDING'";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return false;
    }

    const long long next = (delay_ms <= 0)
        ? now_ms()
        : now_ms() + static_cast<long long>(delay_ms);
    const std::string entry = history_entry(error);

    sqlite3_bind_text(st, 1, error.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, next);
    sqlite3_bind_text(st, 3, entry.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, entry.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, id.c_str(), -1, SQLITE_TRANSIENT);

    const bool done = (sqlite3_step(st) == SQLITE_DONE);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(st);
    return done && changes > 0;
}

// --- 5. MARK_FAILED : abandon apres le nombre maximal de tentatives ---
bool Storage::mark_failed(const std::string& id, const std::string& error) {
    std::lock_guard<std::mutex> lock(mtx_);

    const long long now = now_epoch();
    const std::string entry = history_entry(error);

    const char* sql =
        "UPDATE messages "
        "SET status='FAILED', "
        "    retry_count = retry_count + 1, "
        "    last_error = ?, "
        "    next_attempt_at = 0, "
        "    terminal_at = ?, "
        "    failed_at = ?, "
        "    retry_history = CASE WHEN retry_history = '' THEN ? "
        "                         ELSE retry_history || char(10) || ? END "
        "WHERE id = ? AND status = 'PENDING'";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return false;
    }

    sqlite3_bind_text(st, 1, error.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, now);
    sqlite3_bind_int64(st, 3, now);
    sqlite3_bind_text(st, 4, entry.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, entry.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 6, id.c_str(), -1, SQLITE_TRANSIENT);

    const bool done = (sqlite3_step(st) == SQLITE_DONE);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(st);
    return done && changes > 0;
}

// --- 5b. FAILURES / REQUEUE : inspection et reprise des dead letters ------
std::vector<Message> Storage::failures(int limit) {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<Message> out;

    const char* sql =
        "SELECT id, created_at, payload, priority, status, retry_count,"
        "last_error, next_attempt_at, retry_history, terminal_at, failed_at "
        "FROM messages WHERE status='FAILED' "
        "ORDER BY failed_at DESC, created_at DESC LIMIT ?";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return out;
    }
    sqlite3_bind_int(st, 1, limit);

    while (sqlite3_step(st) == SQLITE_ROW) {
        Message m;
        m.id             = column_text(st, 0);
        m.created_at     = column_text(st, 1);
        m.payload        = column_text(st, 2);
        m.priority       = sqlite3_column_int(st, 3);
        m.status         = column_text(st, 4);
        m.retry_count    = sqlite3_column_int(st, 5);
        m.last_error     = column_text(st, 6);
        m.next_attempt_at = sqlite3_column_int64(st, 7);
        m.retry_history  = column_text(st, 8);
        m.terminal_at    = sqlite3_column_int64(st, 9);
        m.failed_at      = sqlite3_column_int64(st, 10);
        out.push_back(std::move(m));
    }

    sqlite3_finalize(st);
    return out;
}

RequeueOutcome Storage::requeue(const std::string& id) {
    std::lock_guard<std::mutex> lock(mtx_);

    const char* select_sql = "SELECT status FROM messages WHERE id=?";
    sqlite3_stmt* select = nullptr;
    if (sqlite3_prepare_v2(db_, select_sql, -1, &select, nullptr) != SQLITE_OK) {
        return RequeueOutcome::Error;
    }
    sqlite3_bind_text(select, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    const bool found = (sqlite3_step(select) == SQLITE_ROW);
    const std::string status = found ? column_text(select, 0) : std::string{};
    sqlite3_finalize(select);

    if (!found) {
        return RequeueOutcome::NotFound;
    }
    if (status != "FAILED") {
        return RequeueOutcome::NotFailed;
    }

    const char* update_sql =
        "UPDATE messages "
        "SET status='PENDING', retry_count=0, next_attempt_at=0, "
        "    last_error='', terminal_at=0, failed_at=0 "
        "WHERE id=? AND status='FAILED'";

    sqlite3_stmt* update = nullptr;
    if (sqlite3_prepare_v2(db_, update_sql, -1, &update, nullptr) != SQLITE_OK) {
        return RequeueOutcome::Error;
    }
    sqlite3_bind_text(update, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    const bool done = (sqlite3_step(update) == SQLITE_DONE);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(update);

    if (!done) {
        return RequeueOutcome::Error;
    }
    return changes > 0 ? RequeueOutcome::Requeued : RequeueOutcome::NotFailed;
}

long long Storage::requeue_all() {
    std::lock_guard<std::mutex> lock(mtx_);

    const char* sql =
        "UPDATE messages "
        "SET status='PENDING', retry_count=0, next_attempt_at=0, "
        "    last_error='', terminal_at=0, failed_at=0 "
        "WHERE status='FAILED'";

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
        return -1;
    }
    const bool done = (sqlite3_step(st) == SQLITE_DONE);
    const long long changes = done ? sqlite3_changes(db_) : -1;
    sqlite3_finalize(st);
    return changes;
}

// --- 5c. PRUNE : purge des messages terminaux anciens ---------------------
PruneResult Storage::prune(long long success_age_seconds,
                           long long failed_age_seconds,
                           bool vacuum) {
    std::lock_guard<std::mutex> lock(mtx_);

    PruneResult out;

    // Supprime les messages d'un statut donné dont l'horodatage terminal
    // (ou, pour les lignes migrées, created_at) est antérieur à maintenant -
    // age. Les messages PENDING ne sont jamais concernés : ils représentent
    // le travail encore à livrer.
    auto delete_older = [&](const char* status, long long age_seconds) -> long long {
        if (age_seconds <= 0) {
            return 0;
        }

        const char* sql =
            "DELETE FROM messages "
            "WHERE status=? "
            "AND (CASE WHEN terminal_at > 0 THEN terminal_at "
            "          ELSE CAST(strftime('%s', created_at) AS INTEGER) END) "
            "    < (CAST(strftime('%s','now') AS INTEGER) - ?)";

        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
            out.ok = false;
            return 0;
        }

        sqlite3_bind_text(st, 1, status, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 2, age_seconds);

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
