cmake_minimum_required(VERSION 3.16)
project(opal_host_tests C)

set(CMAKE_C_STANDARD 11)
find_package(OpenSSL REQUIRED)

# The same build features as the firmware's Kconfig (components/opal/Kconfig)
option(OPAL_PRIVACY "Privacy extension" ON)
option(OPAL_RENDEZVOUS "Channel rendezvous service" ON)
option(OPAL_SEEN_FILTER "Seen filter in beacons" ON)
set(OPAL_DEFS
    OPAL_FEATURE_PRIVACY=$<BOOL:${OPAL_PRIVACY}>
    OPAL_FEATURE_RENDEZVOUS=$<BOOL:${OPAL_RENDEZVOUS}>
    OPAL_FEATURE_SEEN_FILTER=$<BOOL:${OPAL_SEEN_FILTER}>)

set(OPAL ${CMAKE_CURRENT_SOURCE_DIR}/../../components/opal)
add_executable(opal_tests
    test_opal.c sim.c
    ${OPAL}/src/opal_core.c
    ${OPAL}/src/opal_selftest.c
    ${OPAL}/src/opal_crypto_openssl.c)
target_include_directories(opal_tests PRIVATE ${OPAL}/include ${OPAL}/src)
target_compile_definitions(opal_tests PRIVATE ${OPAL_DEFS})
target_compile_options(opal_tests PRIVATE -Wall -Wextra -Werror -fsanitize=address,undefined -g)
target_link_options(opal_tests PRIVATE -fsanitize=address,undefined)
target_link_libraries(opal_tests PRIVATE OpenSSL::Crypto)

enable_testing()
add_test(NAME opal COMMAND opal_tests)

# Benchmarks (optimised, no sanitizers): bench_opal with the build's features, and a variant without
# the seen filter to measure its effect.
foreach(v default noseen)
    add_executable(bench_opal_${v} bench_opal.c sim.c
        ${OPAL}/src/opal_core.c ${OPAL}/src/opal_selftest.c ${OPAL}/src/opal_crypto_openssl.c)
    target_include_directories(bench_opal_${v} PRIVATE ${OPAL}/include ${OPAL}/src)
    target_compile_options(bench_opal_${v} PRIVATE -O2 -Wall -Wextra)
    target_link_libraries(bench_opal_${v} PRIVATE OpenSSL::Crypto)
endforeach()
target_compile_definitions(bench_opal_default PRIVATE ${OPAL_DEFS})
target_compile_definitions(bench_opal_noseen PRIVATE OPAL_FEATURE_SEEN_FILTER=0)
