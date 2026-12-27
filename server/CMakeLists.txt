FILE(GLOB XMQ_SERVER_FILES CONFIGURE_DEPENDS *.cpp *.h
        Bridge/*
        Cluster/*
        ClientSession/*
        Extensions/*
        Settings/*
        Subscription/*
        interface/*
)

INCLUDE_DIRECTORIES(. Bridge Cluster ClientSession Extensions Settings Subscription)

ADD_LIBRARY(xmq_server_core ${XMQ_SERVER_FILES})

TARGET_LINK_LIBRARIES(xmq_server_core xmq_base xmq_storage xmq_common xmq_service xmq_client)

# Management LDAP login uses the same platform client as the LDAP authentication extension. It is
# optional like the extension: a broker built without LDAP headers still compiles, and LDAP
# management login then reports that LDAP support is not built into the server.
IF (WIN32)
    TARGET_SOURCES(xmq_server_core PRIVATE ${CMAKE_SOURCE_DIR}/extension/ldap/LdapPlatform.cpp)
    TARGET_INCLUDE_DIRECTORIES(xmq_server_core PRIVATE ${CMAKE_SOURCE_DIR}/extension/ldap)
    TARGET_COMPILE_DEFINITIONS(xmq_server_core PRIVATE XMQ_HAVE_LDAP NOMINMAX)
    TARGET_LINK_LIBRARIES(xmq_server_core wldap32 crypt32 ws2_32)
ELSE ()
    FIND_PATH(XMQ_LDAP_INCLUDE_DIR ldap.h)
    FIND_LIBRARY(XMQ_LDAP_LIBRARY NAMES ldap)
    FIND_LIBRARY(XMQ_LDAP_LBER_LIBRARY NAMES lber)
    IF (XMQ_LDAP_INCLUDE_DIR AND XMQ_LDAP_LIBRARY AND XMQ_LDAP_LBER_LIBRARY)
        TARGET_SOURCES(xmq_server_core PRIVATE ${CMAKE_SOURCE_DIR}/extension/ldap/LdapPlatform.cpp)
        TARGET_INCLUDE_DIRECTORIES(xmq_server_core PRIVATE ${XMQ_LDAP_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/extension/ldap)
        TARGET_COMPILE_DEFINITIONS(xmq_server_core PRIVATE XMQ_HAVE_LDAP)
        TARGET_LINK_LIBRARIES(xmq_server_core ${XMQ_LDAP_LIBRARY} ${XMQ_LDAP_LBER_LIBRARY})
    ENDIF ()
ENDIF ()
