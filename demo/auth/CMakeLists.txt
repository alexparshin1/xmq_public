# The demo authentication extension and its command-line client. Both are demonstrations of the
# MQTT 5 enhanced authentication path (SCRAM-SHA-256 and HMAC-SHA256) and are not production
# authenticators.

FIND_PACKAGE(OpenSSL 3.0 QUIET)
IF (OPENSSL_FOUND)
    XMQ_ADD_EXTENSION(xmq_demo_auth SOURCES ${CMAKE_CURRENT_LIST_DIR}/DemoAuthExtension.cpp OPENSSL)
    INSTALL(TARGETS xmq_demo_auth
            LIBRARY DESTINATION lib/xmq-extensions
            RUNTIME DESTINATION lib/xmq-extensions)

    ADD_EXECUTABLE(xmq_demo_auth_cli ${CMAKE_CURRENT_LIST_DIR}/DemoAuthMain.cpp)
    SET_TARGET_PROPERTIES(xmq_demo_auth_cli PROPERTIES OUTPUT_NAME xmq_demo_auth)
    TARGET_LINK_LIBRARIES(xmq_demo_auth_cli xmq_base OpenSSL::Crypto)
ELSE ()
    MESSAGE(STATUS "OpenSSL 3.0 not found: xmq_demo_auth demo extension and client are not built")
ENDIF ()
