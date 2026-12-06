# Legacy code

This directory keeps earlier standalone experiments for reference. Nothing here
is built by the top-level `CMakeLists.txt`.

- `transformation/` — older HTTP/MQTT payload builders and a small TCP socket
  example. The functionality used by the daemon now lives in `src/http_manager.cpp`,
  `src/mqtt_manager.cpp`, and `src/network_manager.cpp`.

If you do not need the history, this directory can be removed without affecting
the daemon, `libdtn`, the tests, or the demo scripts.
