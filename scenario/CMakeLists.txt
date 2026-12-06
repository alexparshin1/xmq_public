FILE(GLOB XMQ_SCENARIO_FILES *.cpp *.h)
# The public worker API belongs to the shared library, not to the static engine used by the
# cluster tests and the unit tests. Compiling it into both would leave xmq_scn with a private
# copy of ScenarioRunner while libxmq_scn_worker.so goes unused.
LIST(REMOVE_ITEM XMQ_SCENARIO_FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/ScenarioApi.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/ScenarioApi.h
)
ADD_LIBRARY(xmq_scenario ${XMQ_SCENARIO_FILES})

# One shared worker owns scenario execution and the typed interval callback: xmq_scn is a thin
# CLI over it, and another host (xmq_runner) can load the same library. The engine sources are
# compiled here as well, so the library does not depend on the static xmq_scenario archive.
ADD_LIBRARY(xmq_scn_worker SHARED
        ScenarioApi.cpp
        ScenarioApi.h
        IntervalData.h
        ${XMQ_SCENARIO_FILES}
)
TARGET_INCLUDE_DIRECTORIES(xmq_scn_worker PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}
)
TARGET_LINK_LIBRARIES(xmq_scn_worker
        xmq_server_core xmq_base xmq_storage xmq_common xmq_client xmq_service
)
