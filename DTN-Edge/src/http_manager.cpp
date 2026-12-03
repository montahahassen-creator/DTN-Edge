#include "http_manager.hpp"
#include "message_manager.hpp"

#include <curl/curl.h>
#include <iostream>

namespace {

// Fonction callback utilisée par libcurl pour stocker le corps de la réponse HTTP
size_t WriteCallback(void* contents, size_t size, size_t nmemb, std::string* userp) {
    size_t total_size = size * nmemb;
    userp->append(static_cast<char*>(contents), total_size);
    return total_size;
}

} // namespace

HttpManager::HttpManager(
    std::string host,
    int port,
    std::string endpoint,
    int timeout_seconds
)
    : host_(std::move(host)),
      port_(port),
      endpoint_(std::move(endpoint)),
      timeout_seconds_(static_cast<long>(timeout_seconds)) {}

bool HttpManager::send_and_wait_ack(const Message& message) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        std::cerr << "[HTTP] Impossible d'initialiser libcurl.\n";
        return false;
    }

    // 1. Construire l'URL complète (ex: http://127.0.0.1:8000/messages)
    std::string url = "http://" + host_ + ":" + std::to_string(port_) + endpoint_;

    // 2. Sérialiser le message en JSON (utilise la fonction existante de MessageManager)
    std::string json_body = MessageManager::to_json(message);

    std::string response_body;
    long http_code = 0;

    // 3. Configurer les headers HTTP (JSON)
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: application/json");

    // 4. Configurer les options de la requête POST
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(json_body.size()));

    // Timeouts (connexion + transfert global) pour ne pas bloquer DTN-Edge
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, timeout_seconds_);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds_);

    // Éviter les signaux sur environnement multi-thread
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    // Récupérer la réponse
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);

    // 5. Exécuter la requête HTTP
    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    // Nettoyer les ressources cURL
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    // 6. Vérifier les erreurs réseau / timeout
    if (res != CURLE_OK) {
        std::cerr << "[HTTP] Echec réseau/timeout : " << curl_easy_strerror(res) << "\n";
        return false;
    }

    // 7. Vérifier le code de statut HTTP (200 OK ou 201 Created uniquement)
    if (http_code != 200 && http_code != 201) {
        std::cerr << "[HTTP] Code HTTP refusé : " << http_code << "\n";
        return false;
    }

    // 8. Vérifier que le JSON de réponse contient bien "ACK" ET le bon message.id
    bool has_ack = (response_body.find("\"ACK\"") != std::string::npos);
    bool has_id  = (response_body.find(message.id) != std::string::npos);

    if (has_ack && has_id) {
        return true;
    }

    std::cerr << "[HTTP] Réponse ACK invalide ou ID incorrect : " << response_body << "\n";
    return false;
}