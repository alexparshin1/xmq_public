ADD_LIBRARY(xmq_utils
        CommandProperties.cpp CommandProperties.h
        RunDefinition.cpp RunDefinition.h
        Utility.cpp Utility.h
        UtilityClient.cpp UtilityClient.h
        UtilityCommandLine.cpp UtilityCommandLine.h
        ExecuteParallel.cpp ExecuteParallel.h
        Reporter.cpp Reporter.h
        Scenario.cpp Scenario.h
        ScenarioCommandLine.cpp ScenarioCommandLine.h
        ResponseRequest.cpp ResponseRequest.h
        ResponseRequestCommandLine.cpp ResponseRequestCommandLine.h
        TuneTool.cpp TuneTool.h)

ADD_EXECUTABLE(xmq_pub
        Publisher.cpp Publisher.h
        PublisherCommandLine.cpp PublisherCommandLine.h)

ADD_EXECUTABLE(xmq_sub
        Subscriber.cpp Subscriber.h
        SubscriberCommandLine.cpp SubscriberCommandLine.h)

# The logic lives in xmq_utils so a test can drive a real exchange through it; only the entry
# point is here.
ADD_EXECUTABLE(xmq_rr
        ResponseRequestMain.cpp)

ADD_EXECUTABLE(xmq_con
        Connections.cpp Connections.h
        ConnectionsCommandLine.cpp ConnectionsCommandLine.h)

ADD_EXECUTABLE(xmq_scn ScenarioMain.cpp)

# Account administration without a running broker. It reads the same configuration a start does and
# writes the same store, so it needs the server's settings and account code and nothing else.
ADD_EXECUTABLE(xmq_passwd PasswordToolMain.cpp)

# The two signals an operator sends a running broker, named. It reads a pid file and calls kill(2),
# so it needs no part of the server and deliberately does not link it.
ADD_EXECUTABLE(xmq_signal SignalToolMain.cpp)

# The count-only view of the broker's live state, over the Control API. It signs in and posts like
# any other client of the interface; the query language lives in the server.
ADD_EXECUTABLE(xmq_query QueryToolMain.cpp)

# Host tuning for a fresh Linux installation. Windows has no sysctl/limits.d/RPS and FreeBSD
# configures these through its own knobs, so the utility is Linux only.
IF (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    ADD_EXECUTABLE(xmq_tune TuneToolMain.cpp)
    TARGET_LINK_LIBRARIES(xmq_tune xmq_utils xmq_base)
ENDIF ()

# The cluster test orchestrator: the same load scenarios, run while the cluster is changed under them.
ADD_EXECUTABLE(xmq_scn_cluster
        ClusterTestMain.cpp
        ClusterTestRunner.cpp ClusterTestRunner.h
        ClusterTestDefinition.cpp ClusterTestDefinition.h
        ClusterTestCommandLine.cpp ClusterTestCommandLine.h)

TARGET_LINK_LIBRARIES(xmq_pub xmq_server_core xmq_base xmq_storage xmq_common xmq_utils xmq_client)
TARGET_LINK_LIBRARIES(xmq_sub xmq_server_core xmq_base xmq_storage xmq_common xmq_utils xmq_client)
TARGET_LINK_LIBRARIES(xmq_rr xmq_server_core xmq_base xmq_storage xmq_common xmq_utils xmq_client)
TARGET_LINK_LIBRARIES(xmq_con xmq_server_core xmq_base xmq_storage xmq_common xmq_utils xmq_client)
TARGET_LINK_LIBRARIES(xmq_passwd xmq_server_core xmq_base xmq_storage xmq_common xmq_client)
TARGET_LINK_LIBRARIES(xmq_signal xmq_base)
TARGET_LINK_LIBRARIES(xmq_query xmq_server_core xmq_base xmq_storage xmq_common xmq_client)
# The shared worker already carries the engine, client, service and common code. Linking those
# archives into the executable as well would give every static (Session::keepAliveTimer, for one)
# two copies and a double free at exit, so xmq_scn links only its own CLI utility code and the
# worker.
TARGET_LINK_LIBRARIES(xmq_scn xmq_utils xmq_scn_worker)
TARGET_LINK_LIBRARIES(xmq_scn_cluster xmq_utils xmq_scn_worker)
