#!/usr/bin/env python3
"""Minimal HTTP upstream used by the DTN-Edge demo and manual tests."""

from http.server import HTTPServer, BaseHTTPRequestHandler
import json

class DTNHttpHandler(BaseHTTPRequestHandler):
    def do_POST(self):
        if self.path != "/messages":
            self.send_response(404)
            self.end_headers()
            return

        content_length = int(self.headers.get('Content-Length', 0))
        post_data = self.rfile.read(content_length)

        try:
            data = json.loads(post_data.decode('utf-8'))
            msg_id = data.get("id", "")
            print(f"[SERVEUR HTTP REÇU] ID={msg_id} | Payload={data.get('payload')}")

            if not msg_id:
                self.send_response(400)
                self.end_headers()
                return

            # Réponse ACK attendue par HttpManager
            ack_payload = json.dumps({
                "status": "ACK",
                "id": msg_id
            }).encode('utf-8')

            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(ack_payload)))
            self.end_headers()
            self.wfile.write(ack_payload)

        except Exception as e:
            print(f"[ERREUR SERVEUR] {e}")
            self.send_response(400)
            self.end_headers()

    # Désactiver les logs HTTP bruts par défaut pour garder le terminal lisible
    def log_message(self, format, *args):
        return

if __name__ == "__main__":
    host, port = "127.0.0.1", 8000
    server = HTTPServer((host, port), DTNHttpHandler)
    print(f"Serveur HTTP DTN-Edge en attente sur http://{host}:{port}/messages")
    server.serve_forever()