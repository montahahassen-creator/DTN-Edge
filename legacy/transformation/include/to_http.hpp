// to_http.hpp - Fonction 1 : message de Data Acquisition -> requête HTTP POST
//
// Fichier indépendant : n'utilise que la bibliothèque standard C++.
#pragma once

#include <string>

// Transforme le message reçu par Data Acquisition en requête HTTP/1.1 POST
// complète, prête à être envoyée sur une socket TCP.
//
//   payload : le message donné au callback de Data Acquisition (sans '\n')
//   host    : adresse du serveur, ex. "192.168.1.10:8080"
//   path    : chemin de l'API,    ex. "/api/mesures"
//
// Retour   : la requête complète (headers + body)
// Exception: std::invalid_argument si un paramètre est invalide
std::string transformer_vers_http(const std::string& payload,
                                  const std::string& host,
                                  const std::string& path);
