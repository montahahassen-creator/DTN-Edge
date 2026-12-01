#include "storage.hpp"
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

    std::cout << "\nMODULE 3 : TESTS REUSSIS !" << std::endl;

    return 0;
}
