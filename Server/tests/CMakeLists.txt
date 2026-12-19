find_package(Threads REQUIRED)
find_path(TEST_YAML_INCLUDE_DIR yaml-cpp/yaml.h)
find_library(TEST_YAML_LIBRARY yaml-cpp)
if(NOT TEST_YAML_INCLUDE_DIR OR NOT TEST_YAML_LIBRARY)
    message(FATAL_ERROR "Offline reader tests require yaml-cpp")
endif()
include_directories(${TEST_YAML_INCLUDE_DIR}
    ../src ../src/bmp ../src/bgp ../src/bgp/linkstate)
add_executable(bmp_parser_tests parseBMP_test.cpp ${BMP_CORE_SRC_FILES})
set_property(TARGET bmp_parser_tests PROPERTY CXX_STANDARD 14)
set_property(TARGET bmp_parser_tests PROPERTY CXX_STANDARD_REQUIRED ON)
target_link_libraries(bmp_parser_tests ${TEST_YAML_LIBRARY} ${CMAKE_THREAD_LIBS_INIT})
if(BMP_PARSER_SANITIZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        message(FATAL_ERROR "Parser sanitizers require GCC or Clang")
    endif()
    set_property(TARGET bmp_parser_tests APPEND_STRING PROPERTY COMPILE_FLAGS
        " -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer")
    set_property(TARGET bmp_parser_tests APPEND_STRING PROPERTY LINK_FLAGS
        " -fsanitize=address,undefined")
endif()
add_test(NAME bmp_parser_tlv COMMAND bmp_parser_tests)
set_tests_properties(bmp_parser_tlv PROPERTIES TIMEOUT 120)

# The client thread and the Redis message bus, built against the stand-in for
# sonic-swss-common in fakes/, which has to come first on the include path.
# close() is wrapped so that the tests see every close of a descriptor, and
# socketpair() so that a test can make the socket pair of a session small.
# Linux only: the tests use --wrap of GNU ld, /proc/self/fd and pthread_timedjoin_np().
if(LINUX)
    add_executable(bmp_client_thread_tests client_thread_test.cpp
        ../src/client_thread.cpp ../src/RedisManager.cpp ../src/redis/MsgBusImpl_redis.cpp
        ${BMP_CORE_SRC_FILES})
    set_property(TARGET bmp_client_thread_tests PROPERTY CXX_STANDARD 14)
    set_property(TARGET bmp_client_thread_tests PROPERTY CXX_STANDARD_REQUIRED ON)
    target_include_directories(bmp_client_thread_tests BEFORE PRIVATE fakes ../src/redis)
    target_compile_definitions(bmp_client_thread_tests PRIVATE REDIS_ENABLED)
    target_link_libraries(bmp_client_thread_tests ${TEST_YAML_LIBRARY} ${CMAKE_THREAD_LIBS_INIT})
    set_property(TARGET bmp_client_thread_tests APPEND_STRING PROPERTY LINK_FLAGS " -Wl,--wrap=close -Wl,--wrap=socketpair")
    if(BMP_PARSER_SANITIZERS)
        set_property(TARGET bmp_client_thread_tests APPEND_STRING PROPERTY COMPILE_FLAGS
            " -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer")
        set_property(TARGET bmp_client_thread_tests APPEND_STRING PROPERTY LINK_FLAGS
            " -fsanitize=address,undefined")
        # A canceled thread passes through "catch (abi::__forced_unwind&)". The C++ runtime
        # has no object for that reference, by design, so keep the null check out of this file.
        set_source_files_properties(../src/client_thread.cpp PROPERTIES COMPILE_FLAGS "-fno-sanitize=null")
    endif()
    add_test(NAME bmp_client_thread COMMAND bmp_client_thread_tests)
    set_tests_properties(bmp_client_thread PROPERTIES TIMEOUT 300)
endif()
