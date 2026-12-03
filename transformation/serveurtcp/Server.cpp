#include <iostream>
#include <string>
#include <cstring>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

using namespace std;

const int PORT = 8080;
const int BUFFER_SIZE = 1024;

int main()
{
    // 1. socket()
    int serverFd = socket(AF_INET, SOCK_STREAM, 0);
    if (serverFd < 0) {
        perror("socket");
        return 1;
    }

    // Bech tnajjem t3awed tlanci el serveur 3al port bla ma testanna
    int opt = 1;
    setsockopt(serverFd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    // 2. bind() : association @IP + numero de port
    sockaddr_in serverAddr{};
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_addr.s_addr = INADDR_ANY;
    serverAddr.sin_port = htons(PORT);

    if (bind(serverFd, (sockaddr*)&serverAddr, sizeof(serverAddr)) < 0) {
        perror("bind");
        close(serverFd);
        return 1;
    }

    // 3. listen() : ecoute des connexions entrantes
    if (listen(serverFd, SOMAXCONN) < 0) {
        perror("listen");
        close(serverFd);
        return 1;
    }
    cout << "Serveur en ecoute sur le port " << PORT << "..." << endl;

    // 4. accept() : bloquant, yestanna client
    sockaddr_in clientAddr{};
    socklen_t clientLen = sizeof(clientAddr);
    int clientFd = accept(serverFd, (sockaddr*)&clientAddr, &clientLen);
    if (clientFd < 0) {
        perror("accept");
        close(serverFd);
        return 1;
    }

    char host[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &clientAddr.sin_addr, host, INET_ADDRSTRLEN);
    cout << "Client connecte : " << host << ":" << ntohs(clientAddr.sin_port) << endl;

    // Serveur ma ysakkerch el socket d'ecoute : ma n7ebbouch client e5er
    close(serverFd);

    // 5. recv() / send() : echange de donnees
    char buffer[BUFFER_SIZE];
    while (true) {
        memset(buffer, 0, BUFFER_SIZE);
        ssize_t n = recv(clientFd, buffer, BUFFER_SIZE - 1, 0);
        if (n <= 0) {
            cout << "Client deconnecte." << endl;
            break;
        }

        string msg(buffer, n);
        cout << "Client : " << msg;

        // Echo : nraja3 nafs el message lel client
        send(clientFd, msg.c_str(), msg.size(), 0);

        if (msg.rfind("exit", 0) == 0)
            break;
    }

    // 6. close()
    close(clientFd);
    return 0;
}

