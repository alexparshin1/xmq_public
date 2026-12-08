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
        ResponseRequestCommandLine.cpp ResponseRequestCommandLine.h)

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
# The shared worker already carries the engine, client, service and common code. Linking those
# archives into the executable as well would give every static (Session::keepAliveTimer, for one)
# two copies and a double free at exit, so xmq_scn links only its own CLI utility code and the
# worker.
TARGET_LINK_LIBRARIES(xmq_scn xmq_utils xmq_scn_worker)
TARGET_LINK_LIBRARIES(xmq_scn_cluster xmq_utils xmq_scn_worker)
