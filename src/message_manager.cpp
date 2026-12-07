
#include "dtn_edge/message_manager.hpp"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <random>
#include <sstream>
#include <iomanip>
#include <ctime>

// =====================================================
// 1. GENERER UN IDENTIFIANT UNIQUE
// =====================================================

namespace {

// Identifiant :
//   <random-process-nonce>-<pid>-<monotonic-ns>-<atomic-counter>
//
// - le nonce rend les redémarrages indépendants ;
// - le pid distingue les processus qui démarreraient au même instant ;
// - le compteur atomique garantit l'unicité entre threads dans un processus ;
// - l'horloge monotone rend les collisions improbables même si deux processus
//   démarrent au même instant.
//
// On ne dépend pas de <random_device> par appel (coûteux et non garanti
// thread-safe sur certaines plateformes) : le générateur est initialisé une
// seule fois.
std::uint64_t make_nonce() {
    std::random_device rd;
    std::mt19937_64 gen(
        (static_cast<std::uint64_t>(rd()) << 32) ^
        static_cast<std::uint64_t>(rd()) ^
        static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count())
    );
    std::uniform_int_distribution<std::uint64_t> dist;
    return dist(gen);
}

const std::uint64_t kProcessNonce = make_nonce();
std::atomic<std::uint64_t> g_counter{0};

std::string hex64(std::uint64_t value) {
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << value;
    return out.str();
}

std::string make_id() {
    const std::uint64_t counter = g_counter.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t now = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const std::uint64_t pid = static_cast<std::uint64_t>(::getpid());

    // 16+1+16+1+16+1+16 = 68 chars, well below the 256-byte id limit.
    return hex64(kProcessNonce) + "-" + hex64(pid) + "-" + hex64(now) + "-" +
           hex64(counter);
}


// =====================================================
// 2. GENERER LA DATE ET L'HEURE
// =====================================================

std::string now_iso() {

    // Récupérer l'heure actuelle
    std::time_t now = std::time(nullptr);

    // Convertir l'heure en UTC
    std::tm utc_time{};

    gmtime_r(&now, &utc_time);

    // Préparer un flux pour formater la date
    std::ostringstream out;

    // Format ISO 8601
    out << std::put_time(
        &utc_time,
        "%Y-%m-%dT%H:%M:%SZ"
    );

    return out.str();
}

} // Fin du namespace anonyme


// =====================================================
// 3. CREER UN MESSAGE
// =====================================================

Message MessageManager::create(
    const std::string& payload,
    int priority
) const {

    // Créer un objet Message vide
    Message m;

    // Générer son identifiant
    m.id = make_id();

    // Ajouter la date de création
    m.created_at = now_iso();

    // Copier les données reçues
    m.payload = payload;

    // Définir la priorité
    m.priority = priority;

    // Le statut et retry_count utilisent
    // leurs valeurs initiales définies dans message.hpp

    return m;
}


// =====================================================
// 4. PROTEGER LES CARACTERES SPECIAUX DU JSON
// =====================================================

std::string MessageManager::json_escape(
    const std::string& value
) {

    std::string result;

    // Parcourir chaque caractère de la chaîne
    for (char c : value) {

        switch (c) {

            case '"':
                result += "\\\"";
                break;

            case '\\':
                result += "\\\\";
                break;

            case '\n':
                result += "\\n";
                break;

            case '\r':
                result += "\\r";
                break;

            case '\t':
                result += "\\t";
                break;

            default:

                // Protéger les autres caractères de contrôle
                if (static_cast<unsigned char>(c) < 0x20) {

                    const char hex[] = "0123456789abcdef";

                    result += "\\u00";
                    result += hex[
                        (static_cast<unsigned char>(c) >> 4) & 0x0F
                    ];
                    result += hex[
                        static_cast<unsigned char>(c) & 0x0F
                    ];

                } else {

                    result += c;
                }

                break;
        }
    }

    return result;
}


// =====================================================
// 5. CONVERTIR UN MESSAGE EN JSON
// =====================================================

std::string MessageManager::to_json(
    const Message& m
) {

    // Construire le JSON à partir des attributs du message
    return "{\"id\":\"" + json_escape(m.id) +
           "\",\"created_at\":\"" + json_escape(m.created_at) +
           "\",\"priority\":" + std::to_string(m.priority) +
           ",\"payload\":\"" + json_escape(m.payload) + "\"}";
}
