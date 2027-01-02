ADD_EXECUTABLE(xmq_runner stand_runner.cpp run_file.cpp run_form.cpp run_setup.cpp run_control.cpp managed_run.cpp dialog.cpp settings_form.cpp tui.cpp platform.cpp)
TARGET_INCLUDE_DIRECTORIES(xmq_runner PRIVATE ${PROJECT_SOURCE_DIR}/scenario)
TARGET_LINK_LIBRARIES(xmq_runner xmq_scn_worker)
IF (WIN32)
    TARGET_LINK_LIBRARIES(xmq_runner iphlpapi psapi)
ENDIF ()
TARGET_COMPILE_FEATURES(xmq_runner PRIVATE cxx_std_20)
TARGET_COMPILE_DEFINITIONS(xmq_runner PRIVATE
    XMQ_RUNNER_VERSION="${VERSION}"
    XMQ_RUNNER_CONF_DIRECTORY="${XMQ_RUNNER_CONF_DIRECTORY}"
    XMQ_RUNNER_CONF_INSTALL_DESTINATION="${XMQ_RUNNER_CONF_INSTALL_DESTINATION}"
    XMQ_RUNNER_STATE_DIRECTORY="${XMQ_RUNNER_STATE_DIRECTORY}")

INSTALL(TARGETS xmq_runner RUNTIME DESTINATION bin COMPONENT runner)
IF (UNIX AND NOT APPLE)
    # Same DT_RPATH as the broker utilities: the runner links the bundled SPTK libraries from
    # <prefix>/lib and must not pick another copy through LD_LIBRARY_PATH.
    SET_TARGET_PROPERTIES(xmq_runner PROPERTIES INSTALL_RPATH "${XMQ_INSTALL_RPATH}")
ENDIF ()

SET(loadTest "${PROJECT_SOURCE_DIR}/LoadTest")
# The package ships a small standard set and one standard run file; a person's own scenarios and
# run files live in ~/.config/xmq/xmq_runner and shadow these, never the other way round.
SET(runnerScenarios
    "${loadTest}/Fan-In-50K-500-50K-50K.scn"
    "${loadTest}/Point-To-Point-50K-50K-50K-100K.scn"
    "${loadTest}/500K-Connections-5000-rate.scn"
    "${loadTest}/Point-To-Point-TLS-50K-50K-50K-100K.scn"
    "${loadTest}/Fan-Out-5-1000-5-250K-5min.scn"
    "${loadTest}/500K-Subscriptions-5000-rate.scn")
INSTALL(FILES ${runnerScenarios} DESTINATION "${XMQ_RUNNER_CONF_INSTALL_DESTINATION}" COMPONENT runner)
INSTALL(PROGRAMS "${loadTest}/Load Testing.run.sh"
    DESTINATION "${XMQ_RUNNER_CONF_INSTALL_DESTINATION}" COMPONENT runner)
SET(runnerScripts stand_run.py stand_run.sh agent_run.py regression.py run_scenario_set.py
    run_load_test.py stand_readiness.py preflight.py make_ip_addresses.py remove_ip_addresses.py
    file_results.py scenario_settings.py broker_persistent_mode.py broker_versions.py)
LIST(TRANSFORM runnerScripts PREPEND "${loadTest}/")
INSTALL(PROGRAMS ${runnerScripts} DESTINATION "${XMQ_RUNNER_CONF_INSTALL_DESTINATION}" COMPONENT runner)
