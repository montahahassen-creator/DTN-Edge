#include <iostream>
#include <string>
#include <cstring>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
 
using namespace std;
 
const int PORT = 8080;
const string SERVER_IP = "127.0.0.1";
const int BUFFER_SIZE = 1024;
 
int main()
{
    // 1. socket()
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        perror("socket");
        return 1;
    }
 
    sockaddr_in serverAddr{};
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(PORT);
    if (inet_pton(AF_INET, SERVER_IP.c_str(), &serverAddr.sin_addr) <= 0) {
        perror("inet_pton");
        close(sock);
        return 1;
    }
 
    // 2. connect() : etablissement de la connexion
    if (connect(sock, (sockaddr*)&serverAddr, sizeof(serverAddr)) < 0) {
        perror("connect");
        close(sock);
        return 1;
    }
    cout << "Connecte au serveur " << SERVER_IP << ":" << PORT
         << " (tape 'exit' pour quitter)" << endl;
 
    // 3. send() / recv() : transfert des donnees
    string input;
    char buffer[BUFFER_SIZE];
    while (true) {
        cout << "> ";
        if (!getline(cin, input))
            break;
        input += "\n";
 
        send(sock, input.c_str(), input.size(), 0);
 
        memset(buffer, 0, BUFFER_SIZE);
        ssize_t n = recv(sock, buffer, BUFFER_SIZE - 1, 0);
        if (n <= 0) {
            cout << "Serveur deconnecte." << endl;
            break;
        }
 
        string reply(buffer, n);
        cout << "Serveur : " << reply;
 
        if (reply.rfind("exit", 0) == 0)
            break;
    }
 
    // 4. close()
    close(sock);
    return 0;
}
 
