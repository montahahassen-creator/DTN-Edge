#include "dtn_edge/storage.hpp"
#include <iostream>
#include <cstdio>
#include <vector>

int main() {
    std::remove("/tmp/dtn_edge_storage_test.db");
    std::remove("/tmp/dtn_edge_storage_test.db-wal");
    std::remove("/tmp/dtn_edge_storage_test.db-shm");

    Storage storage("/tmp/dtn_edge_storage_test.db");

    Message m1;
    m1.id = "1";
    m1.created_at = "2026-11-25T10:03:00";
    m1.payload = "M1";
    m1.priority = 1;

    Message m2;
    m2.id = "2";
    m2.created_at = "2026-11-25T10:00:00";
    m2.payload = "M2";
    m2.priority = 3;

    Message m3;
    m3.id = "3";
    m3.created_at = "2026-11-25T10:02:00";
    m3.payload = "M3";
    m3.priority = 2;

    if (!storage.insert(m1) ||
        !storage.insert(m2) ||
        !storage.insert(m3)) {
        std::cerr << "ERREUR INSERT" << std::endl;
        return 1;
    }

    std::cout << "1. Test insertion : OK" << std::endl;

    auto messages = storage.pending(10);

    if (messages.size() != 3 ||
        messages[0].id != "2" ||
        messages[1].id != "3" ||
        messages[2].id != "1") {
        std::cerr << "ERREUR PENDING : ordre incorrect" << std::endl;
        return 1;
    }

    std::cout << "2. Test pending et priorites : OK" << std::endl;

    if (!storage.mark_retry("2", "Network unavailable")) {
        std::cerr << "ERREUR MARK_RETRY" << std::endl;
        return 1;
    }

    messages = storage.pending(10);

    if (messages[0].id != "2" || messages[0].retry_count != 1) {
        std::cerr << "ERREUR compteur retry" << std::endl;
        return 1;
    }

    std::cout << "3. Test mark_retry : OK" << std::endl;

    if (!storage.mark_sent("2")) {
        std::cerr << "ERREUR MARK_SENT" << std::endl;
        return 1;
    }

    messages = storage.pending(10);

    if (messages.size() != 2) {
        std::cerr << "ERREUR statut SENT" << std::endl;
        return 1;
    }

    std::cout << "4. Test mark_sent : OK" << std::endl;

    if (!storage.mark_failed("1", "max retries reached")) {
        std::cerr << "ERREUR MARK_FAILED" << std::endl;
        return 1;
    }

    messages = storage.pending(10);

    if (messages.size() != 1 || messages[0].id != "3") {
        std::cerr << "ERREUR statut FAILED" << std::endl;
        return 1;
    }

    std::cout << "5. Test mark_failed : OK" << std::endl;

    // 6. Anti-famine : a priorite egale, un message deja retente passe
    //    derriere un message neuf, pour ne pas bloquer la file.
    const char* queue_path = "/tmp/dtn_edge_storage_queue_test.db";

    std::remove(queue_path);
    std::remove((std::string(queue_path) + "-wal").c_str());
    std::remove((std::string(queue_path) + "-shm").c_str());

    {
        Storage queue(queue_path);

        Message older;
        older.id = "older";
        older.created_at = "2026-11-25T11:00:00";
        older.payload = "older";
        older.priority = 0;

        Message newer;
        newer.id = "newer";
        newer.created_at = "2026-11-25T11:01:00";
        newer.payload = "newer";
        newer.priority = 0;

        if (!queue.insert(older) || !queue.insert(newer)) {
            std::cerr << "ERREUR INSERT FILE" << std::endl;
            return 1;
        }

        auto ordered = queue.pending(10);
        if (ordered.size() != 2 || ordered[0].id != "older") {
            std::cerr << "ERREUR ordre initial de la file" << std::endl;
            return 1;
        }

        if (!queue.mark_retry("older", "offline")) {
            std::cerr << "ERREUR MARK_RETRY FILE" << std::endl;
            return 1;
        }

        ordered = queue.pending(10);
        if (ordered.size() != 2 || ordered[0].id != "newer") {
            std::cerr << "ERREUR anti-famine : message retente en tete" << std::endl;
            return 1;
        }

        std::cout << "6. Test anti-famine : OK" << std::endl;
    }

    std::remove(queue_path);
    std::remove((std::string(queue_path) + "-wal").c_str());
    std::remove((std::string(queue_path) + "-shm").c_str());

    // 7. Persistance : un message PENDING survit a la fermeture et a la
    //    reouverture de la base (reprise apres redemarrage).
    const char* persist_path = "/tmp/dtn_edge_storage_persist_test.db";

    std::remove(persist_path);
    std::remove((std::string(persist_path) + "-wal").c_str());
    std::remove((std::string(persist_path) + "-shm").c_str());

    {
        Storage db(persist_path);

        Message persisted;
        persisted.id = "persisted";
        persisted.created_at = "2026-11-25T12:00:00";
        persisted.payload = "survives restart";
        persisted.priority = 0;

        if (!db.insert(persisted)) {
            std::cerr << "ERREUR INSERT PERSISTANCE" << std::endl;
            return 1;
        }
    }

    {
        Storage db(persist_path);
        auto restored = db.pending(10);

        if (restored.size() != 1 ||
            restored[0].id != "persisted" ||
            restored[0].status != "PENDING") {
            std::cerr << "ERREUR reprise apres reouverture" << std::endl;
            return 1;
        }

        std::cout << "7. Test persistance : OK" << std::endl;
    }

    std::remove(persist_path);
    std::remove((std::string(persist_path) + "-wal").c_str());
    std::remove((std::string(persist_path) + "-shm").c_str());

    // 8. Idempotence, lecture par id et compteurs (protocole v2).
    const char* dedup_path = "/tmp/dtn_edge_storage_dedup_test.db";

    std::remove(dedup_path);
    std::remove((std::string(dedup_path) + "-wal").c_str());
    std::remove((std::string(dedup_path) + "-shm").c_str());

    {
        Storage db(dedup_path);

        Message first;
        first.id = "dup";
        first.created_at = "2026-11-25T13:00:00";
        first.payload = "first payload";
        first.priority = 2;

        if (db.insert_unique(first) != InsertOutcome::Inserted) {
            std::cerr << "ERREUR INSERT_UNIQUE (premiere insertion)" << std::endl;
            return 1;
        }

        Message duplicate = first;
        duplicate.payload = "second payload";

        if (db.insert_unique(duplicate) != InsertOutcome::Duplicate) {
            std::cerr << "ERREUR INSERT_UNIQUE (doublon accepte)" << std::endl;
            return 1;
        }

        Message fetched;
        if (!db.get("dup", fetched) ||
            fetched.payload != "first payload" ||
            fetched.priority != 2 ||
            fetched.status != "PENDING") {
            std::cerr << "ERREUR GET" << std::endl;
            return 1;
        }

        const StorageStats counters = db.stats();
        if (counters.total != 1 ||
            counters.pending != 1 ||
            counters.sent != 0 ||
            counters.failed != 0 ||
            counters.retries != 0) {
            std::cerr << "ERREUR STATS" << std::endl;
            return 1;
        }

        std::cout << "8. Test idempotence, get et stats : OK" << std::endl;
    }

    std::remove(dedup_path);
    std::remove((std::string(dedup_path) + "-wal").c_str());
    std::remove((std::string(dedup_path) + "-shm").c_str());

    std::cout << "\nMODULE 3 : TESTS REUSSIS !" << std::endl;

    return 0;
}
