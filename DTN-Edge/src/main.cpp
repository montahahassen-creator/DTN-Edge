#include "data_acquisition.hpp"
#include "message_manager.hpp"
#include "storage.hpp"
#include "queue_manager.hpp"
#include "network_manager.hpp"
#include "http_manager.hpp"

#include <iostream>
#include <exception>
#include <thread>
#include <chrono>
#include <string>

int main(int argc, char* argv[])
{
    try
    {
        // Choisir le protocole de transport via l'argument (TCP par défaut, "http" pour HTTP)
        bool use_http = (argc > 1 && std::string(argv[1]) == "http");

        // 1. Initialiser les modules
        Storage storage("dtn_edge.db");
        MessageManager message_manager;
        QueueManager queue_manager(storage);
        NetworkManager network_manager("127.0.0.1", 9000, 3);
        HttpManager http_manager("127.0.0.1", 8000, "/messages", 3);

        // 2. Demarrer Data Acquisition dans un thread
        DataAcquisition acquisition(
            "/tmp/dtn_edge.sock",

            [&](const std::string& payload) -> bool
            {
                Message message = message_manager.create(payload);

                if (storage.insert(message))
                {
                    std::cout << "Message enregistre : "
                              << message.id << std::endl;
                    return true;
                }

                std::cerr << "Erreur SQLite" << std::endl;
                return false;
            }
        );

        std::thread acquisition_thread(
            [&acquisition]()
            {
                try
                {
                    acquisition.run();
                }
                catch (const std::exception& e)
                {
                    std::cerr << "Erreur Data Acquisition : "
                              << e.what() << std::endl;
                }
            }
        );

        std::cout << "DTN-Edge demarre en mode "
                  << (use_http ? "HTTP (127.0.0.1:8000)" : "TCP (127.0.0.1:9000)")
                  << " !" << std::endl;

        // 3. Boucle de transmission
        while (true)
        {
            // Recuperer les messages PENDING
            std::vector<Message> messages =
                queue_manager.next_batch(5);

            for (const Message& message : messages)
            {
                std::cout << "Envoi du message : "
                          << message.id << std::endl;

                // Envoyer le message via HTTP ou TCP et attendre son ACK
                bool success = use_http
                    ? http_manager.send_and_wait_ack(message)
                    : network_manager.send_and_wait_ack(message);

                if (success)
                {
                    storage.mark_sent(message.id);

                    std::cout << "Message SENT : "
                              << message.id << std::endl;
                }
                else
                {
                    storage.mark_retry(
                        message.id,
                        use_http ? "Erreur HTTP ou ACK" : "Erreur TCP ou ACK"
                    );

                    std::cout << "Message conserve en PENDING : "
                              << message.id << std::endl;
                }
            }

            // Attendre 2 secondes avant la prochaine tentative
            std::this_thread::sleep_for(
                std::chrono::seconds(2)
            );
        }

        acquisition_thread.join();
    }
    catch (const std::exception& e)
    {
        std::cerr << "Erreur principale : "
                  << e.what() << std::endl;
        return 1;
    }

    return 0;
}