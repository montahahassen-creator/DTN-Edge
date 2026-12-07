cmake_minimum_required(VERSION 3.16)

project(DTN_Edge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# CTest is enabled at the top level so `ctest` finds every registered test.
enable_testing()

include(GNUInstallDirs)
find_package(Threads REQUIRED)

# Options useful for embedded/Buildroot images and CI.
option(DTN_BUILD_DAEMON "Build the local acquisition daemon" ON)
option(DTN_BUILD_LIBDTN "Build the application client library" ON)
option(DTN_BUILD_EXAMPLES "Build libdtn usage examples" ON)
option(DTN_BUILD_TESTS "Build the test suite and register it with CTest" ON)
option(DTN_SANITIZE "Enable sanitizers, e.g. address,undefined" OFF)
option(DTN_INSTALL_SYSTEMD "Install the systemd unit for dtn_edge" OFF)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra)
endif()

if(DTN_SANITIZE)
    add_compile_options(-fsanitize=${DTN_SANITIZE} -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${DTN_SANITIZE})
endif()

# Python is only needed for the end-to-end guarantee tests.
if(DTN_BUILD_TESTS AND DTN_BUILD_DAEMON)
    find_package(Python3 COMPONENTS Interpreter QUIET)
endif()

# --- Public application API: libdtn ---
if(DTN_BUILD_LIBDTN)
    add_library(dtn STATIC
        libdtn/src/client.cpp
    )

    target_include_directories(dtn PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/libdtn/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    )

    target_link_libraries(dtn PUBLIC
        Threads::Threads
    )

    install(TARGETS dtn
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
    install(FILES libdtn/include/dtn/client.hpp
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/dtn
    )

    if(DTN_BUILD_EXAMPLES)
        add_executable(dtn_send_example
            libdtn/examples/send.cpp
        )
        target_link_libraries(dtn_send_example PRIVATE dtn)
    endif()

    if(DTN_BUILD_TESTS)
        add_executable(test_libdtn
            libdtn/tests/client_test.cpp
        )
        target_link_libraries(test_libdtn PRIVATE dtn)
        add_test(NAME libdtn_client COMMAND test_libdtn)
    endif()
endif()

# --- Daemon: ingestion + SQLite spool + transports ---
if(DTN_BUILD_DAEMON)
    find_package(CURL REQUIRED)
    find_package(SQLite3 REQUIRED)
    find_package(OpenSSL REQUIRED)

    add_executable(dtn_edge
        src/main.cpp
        src/config.cpp
        src/log.cpp
        src/data_acquisition.cpp
        src/message_manager.cpp
        src/storage.cpp
        src/network_manager.cpp
        src/http_manager.cpp
        src/mqtt_manager.cpp
        src/transport.cpp
    )

    target_include_directories(dtn_edge PRIVATE
        include
    )

    target_link_libraries(dtn_edge PRIVATE
        SQLite::SQLite3
        Threads::Threads
        CURL::libcurl
        OpenSSL::SSL
        OpenSSL::Crypto
    )

    install(TARGETS dtn_edge
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
    install(FILES etc/dtn-edge/config.yaml.example
        DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/dtn-edge
    )
    if(DTN_INSTALL_SYSTEMD)
        install(FILES packaging/dtn-edge.service
            DESTINATION lib/systemd/system
        )
    endif()

    # --- Self-contained daemon integration tests ---
    if(DTN_BUILD_TESTS)
        add_executable(test_storage
            tests/test_storage.cpp
            src/storage.cpp
            src/log.cpp
        )
        target_include_directories(test_storage PRIVATE include)
        target_link_libraries(test_storage PRIVATE
            SQLite::SQLite3
            Threads::Threads
        )

        add_executable(test_config
            tests/test_config.cpp
            src/config.cpp
        )
        target_include_directories(test_config PRIVATE include)

        add_executable(test_acquisition
            tests/test_acquisition.cpp
            src/data_acquisition.cpp
            src/log.cpp
        )
        target_include_directories(test_acquisition PRIVATE include)
        target_link_libraries(test_acquisition PRIVATE
            Threads::Threads
        )

        add_executable(test_tcp_transport
            tests/test_tcp_transport.cpp
            src/network_manager.cpp
            src/message_manager.cpp
            src/log.cpp
        )
        target_include_directories(test_tcp_transport PRIVATE include)
        target_link_libraries(test_tcp_transport PRIVATE
            Threads::Threads
        )

        add_executable(test_http_transport
            tests/test_http_transport.cpp
            src/http_manager.cpp
            src/message_manager.cpp
            src/log.cpp
        )
        target_include_directories(test_http_transport PRIVATE include)
        target_link_libraries(test_http_transport PRIVATE
            CURL::libcurl
            Threads::Threads
        )

        add_executable(test_mqtt_transport
            tests/test_mqtt_transport.cpp
            src/mqtt_manager.cpp
            src/transport.cpp
            src/log.cpp
        )
        target_include_directories(test_mqtt_transport PRIVATE include)
        target_link_libraries(test_mqtt_transport PRIVATE
            Threads::Threads
            OpenSSL::SSL
            OpenSSL::Crypto
        )

        add_test(NAME storage COMMAND test_storage)
        add_test(NAME config COMMAND test_config)
        add_test(NAME acquisition COMMAND test_acquisition)
        add_test(NAME tcp_transport COMMAND test_tcp_transport)
        add_test(NAME http_transport COMMAND test_http_transport)
        add_test(NAME mqtt_transport COMMAND test_mqtt_transport)

        # End-to-end tests for the six delivery/reliability guarantees.
        if(Python3_Interpreter_FOUND)
            add_test(NAME guarantees
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_guarantees.py
                    --daemon $<TARGET_FILE:dtn_edge>
                    --root ${CMAKE_CURRENT_SOURCE_DIR}
            )
            set_tests_properties(guarantees PROPERTIES TIMEOUT 240)

            add_test(NAME metrics_plot
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_metrics_plot.py
                    --root ${CMAKE_CURRENT_SOURCE_DIR}
            )
        endif()
    endif()
endif()
