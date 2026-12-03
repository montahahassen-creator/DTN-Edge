cmake_minimum_required(VERSION 3.16)

project(DTN_Edge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)
find_package(CURL REQUIRED)
find_package(SQLite3 REQUIRED)

# Programme principal : les modules DTN-Edge
add_executable(dtn_edge
    src/main.cpp
    src/data_acquisition.cpp
    src/message_manager.cpp
    src/storage.cpp
    src/network_manager.cpp
    src/http_manager.cpp
)

target_include_directories(dtn_edge PRIVATE
    include
)

target_link_libraries(dtn_edge PRIVATE
    SQLite::SQLite3
    Threads::Threads
    CURL::libcurl
)

# Test independant du module SQLite Storage
add_executable(test_storage
    test_storage.cpp
    src/storage.cpp
)

target_include_directories(test_storage PRIVATE
    include
)

target_link_libraries(test_storage PRIVATE
    SQLite::SQLite3
    Threads::Threads
)

# Test independant du module HTTP
add_executable(test_http
    src/test_http.cpp
    src/http_manager.cpp
    src/message_manager.cpp
)

target_include_directories(test_http PRIVATE
    include
)

target_link_libraries(test_http PRIVATE
    CURL::libcurl
)