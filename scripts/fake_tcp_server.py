#!/usr/bin/env python3
"""Minimal raw-TCP upstream used by the DTN-Edge demo and manual tests."""

import socket
import json

HOST = "127.0.0.1"
PORT = 9000

server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)

server.bind((HOST, PORT))
server.listen(5)

print(f"Serveur DTN-Edge en attente sur {HOST}:{PORT}")

while True:
    connection, address = server.accept()

    with connection:
        print("Connexion reçue :", address)

        file = connection.makefile("r", encoding="utf-8")

        for line in file:
            try:
                message = json.loads(line)

                message_id = message["id"]

                print("Message reçu :", message)

                response = f"ACK {message_id}\n"
                connection.sendall(response.encode("utf-8"))

                print("ACK envoyé :", message_id)

            except (json.JSONDecodeError, KeyError):
                connection.sendall(b"ERR\n")
                print("Message JSON invalide")