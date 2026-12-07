// Unit tests for the SQLite spool: ordering, retries, conditional
// transitions, scheduling, persistence, idempotence, retention, dead-letter
// recovery, concurrent writers, and migration of a legacy database.

#include "dtn_edge/storage.hpp"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void check(bool condition, const std::string& message) {
    if (!condition) {
        ++g_failures;
        std::cerr << "FAIL: " << message << "\n";
    }
}

void remove_db(const std::string& path) {
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());
}

Message make_message(const std::string& id,
                     const std::string& payload,
                     int priority = 0,
                     const std::string& created_at = "2026-11-25T10:00:00") {
    Message message;
    message.id = id;
    message.created_at = created_at;
    message.payload = payload;
    message.priority = priority;
    return message;
}

long long now_seconds() {
    return static_cast<long long>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()
        ).count()
    );
}

void test_basic_flow() {
    const std::string path = "/tmp/opencode/dtn_edge_storage_test.db";
    remove_db(path);

    Storage storage(path);

    Message m1 = make_message("1", "M1", 1, "2026-11-25T10:03:00");
    Message m2 = make_message("2", "M2", 3, "2026-11-25T10:00:00");
    Message m3 = make_message("3", "M3", 2, "2026-11-25T10:02:00");

    check(storage.insert(m1) && storage.insert(m2) && storage.insert(m3),
          "initial insert");

    auto messages = storage.pending(10);
    check(messages.size() == 3 &&
          messages[0].id == "2" && messages[1].id == "3" &&
          messages[2].id == "1",
          "pending orders by priority");

    check(storage.mark_retry("2", "Network unavailable"), "mark_retry");
    messages = storage.pending(10);
    check(messages[0].id == "2" && messages[0].retry_count == 1,
          "retry counter increments");

    check(storage.mark_sent("2"), "mark_sent");
    messages = storage.pending(10);
    check(messages.size() == 2, "SENT leaves the pending set");

    check(!storage.mark_sent("2"),
          "mark_sent is conditional on PENDING");
    check(storage.acknowledge("3") == AckOutcome::NotSent,
          "ack refuses PENDING");
    check(storage.acknowledge("missing") == AckOutcome::NotFound,
          "ack rejects unknown id");
    check(storage.acknowledge("2") == AckOutcome::Delivered,
          "ack delivers SENT");
    check(storage.acknowledge("2") == AckOutcome::AlreadyDelivered,
          "ack is idempotent");

    Message delivered;
    check(storage.get("2", delivered) && delivered.status == "DELIVERED",
          "DELIVERED is persisted");
    check(storage.stats().delivered == 1, "delivered counter");

    check(storage.mark_failed("1", "max retries reached"), "mark_failed");
    messages = storage.pending(10);
    check(messages.size() == 1 && messages[0].id == "3",
          "FAILED leaves the pending set");

    remove_db(path);
}

void test_anti_famine() {
    const std::string path = "/tmp/opencode/dtn_edge_storage_queue_test.db";
    remove_db(path);

    {
        Storage queue(path);

        Message older = make_message("older", "older", 0, "2026-11-25T11:00:00");
        Message newer = make_message("newer", "newer", 0, "2026-11-25T11:01:00");

        check(queue.insert(older) && queue.insert(newer), "insert queue");

        auto ordered = queue.pending(10);
        check(ordered.size() == 2 && ordered[0].id == "older",
              "initial FIFO order");

        check(queue.mark_retry("older", "offline"), "mark_retry older");
        ordered = queue.pending(10);
        check(ordered.size() == 2 && ordered[0].id == "newer",
              "already-retried message moves behind fresh work");
    }

    remove_db(path);
}

void test_persistence() {
    const std::string path = "/tmp/opencode/dtn_edge_storage_persist_test.db";
    remove_db(path);

    {
        Storage db(path);
        check(db.insert(make_message("persisted", "survives restart")),
              "insert persisted");
    }

    {
        Storage db(path);
        auto restored = db.pending(10);
        check(restored.size() == 1 && restored[0].id == "persisted" &&
              restored[0].status == "PENDING",
              "PENDING survives reopen");
    }

    remove_db(path);
}

void test_idempotence_and_stats() {
    const std::string path = "/tmp/opencode/dtn_edge_storage_dedup_test.db";
    remove_db(path);

    {
        Storage db(path);

        Message first = make_message("dup", "first payload", 2,
                                     "2026-11-25T13:00:00");
        check(db.insert_unique(first) == InsertOutcome::Inserted,
              "first insert_unique");

        Message duplicate = first;
        duplicate.payload = "second payload";
        check(db.insert_unique(duplicate) == InsertOutcome::Duplicate,
              "duplicate insert_unique");

        Message fetched;
        check(db.get("dup", fetched) && fetched.payload == "first payload" &&
              fetched.priority == 2 && fetched.status == "PENDING",
              "duplicate did not overwrite");

        const StorageStats counters = db.stats();
        check(counters.total == 1 && counters.pending == 1 &&
              counters.sent == 0 && counters.failed == 0 &&
              counters.retries == 0,
              "stats after dedup");
    }

    remove_db(path);
}

void test_retention() {
    const std::string path = "/tmp/opencode/dtn_edge_storage_prune_test.db";
    remove_db(path);

    {
        Storage db(path);

        const long long now = now_seconds();
        const long long old = now - 3600;

        // Retention is based on the terminal timestamp, not on created_at.
        // Insert terminal rows directly so the test controls those timestamps.
        Message old_sent = make_message("old-sent", "old-sent");
        old_sent.status = "SENT";
        old_sent.terminal_at = old;

        Message old_failed = make_message("old-failed", "old-failed");
        old_failed.status = "FAILED";
        old_failed.terminal_at = old;
        old_failed.failed_at = old;

        Message old_delivered = make_message("old-delivered", "old-delivered");
        old_delivered.status = "DELIVERED";
        old_delivered.terminal_at = old;

        Message fresh_sent = make_message("fresh-sent", "fresh-sent");
        fresh_sent.status = "SENT";
        fresh_sent.terminal_at = now;

        Message old_pending = make_message("old-pending", "old-pending");
        old_pending.created_at = "2000-01-01T00:00:00Z";

        check(db.insert(old_sent) && db.insert(old_failed) &&
              db.insert(old_delivered) && db.insert(fresh_sent) &&
              db.insert(old_pending),
              "insert retention rows");

        const PruneResult disabled = db.prune(0, 0, false);
        check(disabled.ok && disabled.deleted == 0,
              "zero ages disable retention");

        const PruneResult result = db.prune(60, 60, false);
        check(result.ok && result.sent == 1 && result.failed == 1 &&
              result.delivered == 1 && result.deleted == 3,
              "prune counters");

        Message probe;
        check(!db.get(old_sent.id, probe) && !db.get(old_failed.id, probe) &&
              !db.get(old_delivered.id, probe),
              "old terminal rows removed");
        check(db.get(fresh_sent.id, probe),
              "fresh terminal row retained");
        check(db.get(old_pending.id, probe) && probe.status == "PENDING",
              "PENDING is never pruned");
    }

    remove_db(path);
}

void test_per_message_scheduling() {
    const std::string path = "/tmp/opencode/dtn_edge_storage_schedule_test.db";
    remove_db(path);

    {
        Storage db(path);
        check(db.insert(make_message("scheduled", "payload")),
              "insert scheduled");

        check(db.mark_retry("scheduled", "temporary outage", 400),
              "schedule retry with delay");

        auto due = db.pending(10);
        check(due.empty(), "delayed retry is not eligible immediately");

        const int delay = db.next_due_delay_ms();
        check(delay > 0 && delay <= 400,
              "next_due_delay_ms reflects the scheduled delay, got " +
              std::to_string(delay));

        std::this_thread::sleep_for(std::chrono::milliseconds(500));

        due = db.pending(10);
        check(due.size() == 1 && due[0].id == "scheduled" &&
              due[0].retry_count == 1,
              "retry becomes eligible once due");
        check(!due[0].retry_history.empty(),
              "retry history records the failure");
        check(due[0].last_error == "temporary outage",
              "last_error records the reason");

        check(db.mark_retry("scheduled", "immediate", 0),
              "immediate retry");
        due = db.pending(10);
        check(due.size() == 1 && due[0].retry_count == 2,
              "zero-delay retry is immediately eligible");
        check(db.next_due_delay_ms() == 0,
              "due queue reports zero delay");
    }

    remove_db(path);
}

void test_dead_letter_recovery() {
    const std::string path = "/tmp/opencode/dtn_edge_storage_failed_test.db";
    remove_db(path);

    {
        Storage db(path);

        check(db.insert(make_message("dead-1", "one")), "insert dead-1");
        check(db.insert(make_message("dead-2", "two")), "insert dead-2");
        check(db.insert(make_message("alive", "three")), "insert alive");

        check(db.mark_failed("dead-1", "connection refused"),
              "mark dead-1 FAILED");
        check(db.mark_failed("dead-2", "timeout"), "mark dead-2 FAILED");

        const std::vector<Message> failures = db.failures(10);
        check(failures.size() == 2, "failures lists dead letters");
        check(!failures[0].retry_history.empty(),
              "dead letters keep a failure history");

        check(db.requeue("missing") == RequeueOutcome::NotFound,
              "requeue unknown id");
        check(db.requeue("alive") == RequeueOutcome::NotFailed,
              "requeue refuses non-FAILED");
        check(db.requeue("dead-1") == RequeueOutcome::Requeued,
              "requeue a dead letter");

        Message requeued;
        check(db.get("dead-1", requeued) && requeued.status == "PENDING" &&
              requeued.retry_count == 0 && requeued.next_attempt_at == 0,
              "requeue resets the retry budget");

        check(db.requeue_all() == 1, "requeue_all moves the remaining one");
        check(db.failures(10).empty(), "no FAILED rows remain");

        const StorageStats counters = db.stats();
        check(counters.pending == 3 && counters.failed == 0,
              "stats after recovery");
    }

    remove_db(path);
}

void test_concurrent_writers() {
    const std::string path = "/tmp/opencode/dtn_edge_storage_concurrent_test.db";
    remove_db(path);

    {
        Storage db(path);

        constexpr int kThreads = 8;
        constexpr int kPerThread = 50;
        std::atomic<int> inserted{0};
        std::atomic<int> errors{0};
        std::vector<std::thread> threads;

        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t]() {
                for (int i = 0; i < kPerThread; ++i) {
                    const std::string id =
                        "t" + std::to_string(t) + "-" + std::to_string(i);
                    const InsertOutcome outcome = db.insert_unique(
                        make_message(id, "payload-" + id)
                    );
                    if (outcome == InsertOutcome::Inserted) {
                        ++inserted;
                    }
                    else {
                        ++errors;
                    }
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }

        check(errors == 0, "no concurrent unique insert should fail");
        check(inserted == kThreads * kPerThread,
              "every concurrent unique insert stored once");
        check(db.stats().total == kThreads * kPerThread,
              "concurrent total count");

        // The same id from many threads must produce exactly one row.
        std::atomic<int> winners{0};
        std::atomic<int> duplicates{0};
        threads.clear();
        for (int t = 0; t < 16; ++t) {
            threads.emplace_back([&]() {
                const InsertOutcome outcome =
                    db.insert_unique(make_message("contended", "same"));
                if (outcome == InsertOutcome::Inserted) {
                    ++winners;
                }
                else if (outcome == InsertOutcome::Duplicate) {
                    ++duplicates;
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }

        check(winners == 1, "exactly one thread inserts a contended id");
        check(duplicates == 15, "all other contenders observe a duplicate");
        check(db.stats().total == kThreads * kPerThread + 1,
              "contended id stored once");
    }

    remove_db(path);
}

void test_legacy_schema_migration() {
    const std::string path = "/tmp/opencode/dtn_edge_storage_migration_test.db";
    remove_db(path);

    {
        sqlite3* db = nullptr;
        check(sqlite3_open(path.c_str(), &db) == SQLITE_OK,
              "open legacy database");
        const char* sql =
            "CREATE TABLE messages ("
            "id TEXT PRIMARY KEY,"
            "created_at TEXT NOT NULL,"
            "payload TEXT NOT NULL,"
            "priority INTEGER NOT NULL,"
            "status TEXT NOT NULL,"
            "retry_count INTEGER NOT NULL DEFAULT 0,"
            "last_error TEXT NOT NULL DEFAULT ''"
            ");"
            "INSERT INTO messages VALUES "
            "('legacy','2026-01-01T00:00:00','old','0','PENDING','2','x');";
        char* error = nullptr;
        check(sqlite3_exec(db, sql, nullptr, nullptr, &error) == SQLITE_OK,
              "create legacy schema");
        if (error != nullptr) {
            sqlite3_free(error);
        }
        sqlite3_close(db);
    }

    {
        Storage db(path);

        Message legacy;
        check(db.get("legacy", legacy),
              "legacy row readable after migration");
        check(legacy.next_attempt_at == 0 && legacy.retry_history.empty() &&
              legacy.terminal_at == 0 && legacy.failed_at == 0,
              "new columns have migration-safe defaults");

        check(db.mark_retry("legacy", "migrated", 10),
              "new scheduling column is usable");
        check(db.mark_failed("legacy", "done"),
              "new failure columns are usable");
    }

    remove_db(path);
}

} // namespace

int main() {
    std::filesystem::create_directories("/tmp/opencode");

    test_basic_flow();
    test_anti_famine();
    test_persistence();
    test_idempotence_and_stats();
    test_retention();
    test_per_message_scheduling();
    test_dead_letter_recovery();
    test_concurrent_writers();
    test_legacy_schema_migration();

    if (g_failures != 0) {
        std::cerr << g_failures << " storage test(s) failed\n";
        return 1;
    }

    std::cout << "storage tests passed\n";
    return 0;
}
