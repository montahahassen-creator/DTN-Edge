// to_http.cpp - Fonction 1 : message de Data Acquisition -> requête HTTP POST

#include "to_http.hpp"

#include <stdexcept>

std::string transformer_vers_http(const std::string& payload,
                                  const std::string& host,
                                  const std::string& path)
{
    // 1. Nettoyer le message : enlever un éventuel '\r' final
    //    (cas d'un client qui envoie "\r\n" au lieu de "\n")
    std::string body = payload;
    if (!body.empty() && body.back() == '\r') {
        body.pop_back();
    }

    // 2. Vérifier les paramètres
    if (body.empty()) {
        throw std::invalid_argument("HTTP : message vide");
    }
    if (host.empty()) {
        throw std::invalid_argument("HTTP : host vide");
    }
    if (path.empty() || path[0] != '/') {
        throw std::invalid_argument("HTTP : path doit commencer par '/'");
    }

    // Un retour à la ligne dans host ou path casserait la requête
    if (host.find_first_of("\r\n") != std::string::npos ||
        path.find_first_of("\r\n") != std::string::npos) {
        throw std::invalid_argument("HTTP : \\r ou \\n interdit dans host/path");
    }

    // 3. Type du contenu : JSON si le message ressemble à un objet JSON
    std::string content_type = "text/plain";
    if (body.front() == '{' && body.back() == '}') {
        content_type = "application/json";
    }

    // 4. Construire la requête :
    //    ligne de requête + headers + ligne vide + body
    std::string request;
    request.reserve(200 + body.size());

    request += "POST " + path + " HTTP/1.1\r\n";
    request += "Host: " + host + "\r\n";
    request += "Content-Type: " + content_type + "\r\n";
    request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    request += "Connection: keep-alive\r\n";
    request += "\r\n";              // ligne vide : fin des headers
    request += body;                // body : le message tel quel

    return request;
}
