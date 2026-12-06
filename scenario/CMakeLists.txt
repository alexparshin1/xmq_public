FILE(GLOB XMQ_SCENARIO_FILES *.cpp *.h)
ADD_LIBRARY(xmq_scenario ${XMQ_SCENARIO_FILES})

# One shared worker owns scenario execution and the typed interval callback: xmq_scn is a thin
# CLI over it, and another host (xmq_runner) can load the same library. The engine sources are
# compiled here as well, so the library does not depend on the static xmq_scenario archive.
# The archive keeps its own copy for xmq_unit_tests, which loads no shared library: linking the
# worker into the test binary pulled the client and server code in beside the test's own.
# Shared where the platform supports one. On Windows every XMQ class is declared
# __declspec(dllexport) and compiled into each consumer, so a DLL carrying the same engine would
# collide with those definitions in xmq_scn and xmq_scn_cluster; there the worker is an ordinary
# static library, linked the way the engine was before it.
IF (WIN32)
    ADD_LIBRARY(xmq_scn_worker STATIC
            ScenarioApi.cpp
            ScenarioApi.h
            IntervalData.h
            ${XMQ_SCENARIO_FILES}
    )
ELSE ()
    ADD_LIBRARY(xmq_scn_worker SHARED
            ScenarioApi.cpp
            ScenarioApi.h
            IntervalData.h
            ${XMQ_SCENARIO_FILES}
    )
ENDIF ()
TARGET_INCLUDE_DIRECTORIES(xmq_scn_worker PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}
)
TARGET_LINK_LIBRARIES(xmq_scn_worker
        xmq_server_core xmq_base xmq_storage xmq_common xmq_client xmq_service
)
