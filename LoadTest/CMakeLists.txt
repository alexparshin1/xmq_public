# What the load generator needs beside it, and it is not the same everywhere.
#
# The shell scripts drive xmq_scn and tune a host for a load test; the Python host checks and
# runner helpers are cross-platform and are installed by xmq_runner/CMakeLists.txt with the
# runner component (including on Windows). This shared share/xmq copy is Unix-only: it also
# carries the shell wrappers and setup/ tuning, which are Linux or Unix tools. The setup/ tree is
# Linux and only Linux - sysctl.d, limits.d, modules-load.d, an nftables rule and a systemd unit
# have no meaning on FreeBSD or Windows.
FILE(GLOB XMQ_SCN_FILES *.sh)
# preflight.sh became preflight.py in 1.2.1; the filter keeps a stale copy in an old
# checkout from being installed. packages/baseline/expected-removals.txt declares its removal.
# make_ip_addresses.sh became make_ip_addresses.py in 1.2.1; the filter keeps a stale copy in an old
# checkout from being installed. packages/baseline/expected-removals.txt declares its removal.
# remove_ip_addresses.sh became remove_ip_addresses.py in 1.2.1; the filter keeps a stale copy in an
# old checkout from being installed. packages/baseline/expected-removals.txt declares its removal.
LIST(FILTER XMQ_SCN_FILES EXCLUDE REGEX "/preflight\\.sh$")
LIST(APPEND XMQ_SCN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/preflight.py")
# stand_readiness.sh became stand_readiness.py in 1.2.1; the filter keeps a stale copy in an old
# checkout from being installed.
LIST(FILTER XMQ_SCN_FILES EXCLUDE REGEX "/stand_readiness\\.sh$")
LIST(APPEND XMQ_SCN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/stand_readiness.py")
# broker_versions.sh became broker_versions.py in 1.2.1; the filter keeps a stale copy in an old
# checkout from being installed. packages/baseline/expected-removals.txt declares its removal.
LIST(FILTER XMQ_SCN_FILES EXCLUDE REGEX "/broker_versions\\.sh$")
LIST(APPEND XMQ_SCN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/broker_versions.py")
LIST(APPEND XMQ_SCN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/broker_persistent_mode.py")
# make_ip_addresses.sh became make_ip_addresses.py in 1.2.1; the filter keeps a stale copy in an old
# checkout from being installed. packages/baseline/expected-removals.txt declares its removal.
LIST(FILTER XMQ_SCN_FILES EXCLUDE REGEX "/make_ip_addresses\\.sh$")
LIST(APPEND XMQ_SCN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/make_ip_addresses.py")
# remove_ip_addresses.sh became remove_ip_addresses.py in 1.2.1; the filter keeps a stale copy in an
# old checkout from being installed. packages/baseline/expected-removals.txt declares its removal.
LIST(FILTER XMQ_SCN_FILES EXCLUDE REGEX "/remove_ip_addresses\\.sh$")
LIST(APPEND XMQ_SCN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/remove_ip_addresses.py")
# run_load_test.sh became run_load_test.py in 1.2.1; the filter keeps a stale copy in an old
# checkout from being installed. packages/baseline/expected-removals.txt declares its removal.
LIST(FILTER XMQ_SCN_FILES EXCLUDE REGEX "/run_load_test\\.sh$")
LIST(APPEND XMQ_SCN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/run_load_test.py")
# run_scenario_set.sh became run_scenario_set.py in 1.2.1; the filter keeps a stale copy in an old
# checkout from being installed. packages/baseline/expected-removals.txt declares its removal.
LIST(FILTER XMQ_SCN_FILES EXCLUDE REGEX "/run_scenario_set\\.sh$")
LIST(APPEND XMQ_SCN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/run_scenario_set.py")
LIST(APPEND XMQ_SCN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/scenario_settings.py")
# stand_run.sh stays for one release as a wrapper around stand_run.py: old .run.sh files exec it.
LIST(APPEND XMQ_SCN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/stand_run.py")
# agent_run.sh became agent_run.py in 1.2.1; the filter keeps a stale copy in an old
# checkout from being installed. packages/baseline/expected-removals.txt declares its removal.
LIST(FILTER XMQ_SCN_FILES EXCLUDE REGEX "/agent_run\\.sh$")
LIST(APPEND XMQ_SCN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/agent_run.py")
# regression.sh became regression.py in 1.2.1; the filter keeps a stale copy in an old
# checkout from being installed. packages/baseline/expected-removals.txt declares its removal.
LIST(FILTER XMQ_SCN_FILES EXCLUDE REGEX "/regression\\.sh$")
LIST(APPEND XMQ_SCN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/regression.py")
# The one standard run file belongs to the runner package directory, not to share/xmq.
LIST(FILTER XMQ_SCN_FILES EXCLUDE REGEX "/Load Testing\\.run\\.sh$")
# Local to our own machines and ignored by git (see .gitignore): the glob would still find them on a
# disk that has them, and the 0.9.18 package shipped both that way.
LIST(FILTER XMQ_SCN_FILES EXCLUDE REGEX "/(aws_campaign|init_environment_client-host)\\.sh$")
# Never install dot-files: CMake's glob matches hidden files, and a stray local script
# (.run-fanout-v3.sh on one machine) made the install fail on a file that was not in git.
LIST(FILTER XMQ_SCN_FILES EXCLUDE REGEX "/\\.[^/]*$")
FILE(GLOB XMQ_SCN_SYSCTL_FILES setup/sysctl.d/*.conf)
FILE(GLOB XMQ_SCN_LIMITS_FILES setup/limits.d/*.conf)
FILE(GLOB XMQ_SCN_MODULES_FILES setup/modules-load.d/*.conf)
FILE(GLOB XMQ_SCN_NFTABLES_FILES setup/nftables.d/*.nft)
FILE(GLOB XMQ_SCN_SYSTEMD_FILES setup/systemd/*.service)

IF (NOT WIN32)
    INSTALL(PROGRAMS ${XMQ_SCN_FILES} DESTINATION share/xmq)
ENDIF ()

IF (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    INSTALL(FILES ${XMQ_SCN_SYSCTL_FILES} DESTINATION share/xmq/setup/sysctl.d)
    INSTALL(FILES ${XMQ_SCN_LIMITS_FILES} DESTINATION share/xmq/setup/limits.d)
    INSTALL(FILES ${XMQ_SCN_MODULES_FILES} DESTINATION share/xmq/setup/modules-load.d)
    INSTALL(FILES ${XMQ_SCN_NFTABLES_FILES} DESTINATION share/xmq/setup/nftables.d)
    INSTALL(FILES ${XMQ_SCN_SYSTEMD_FILES} DESTINATION share/xmq/setup/systemd)
    INSTALL(FILES setup/README.md DESTINATION share/xmq/setup)
ENDIF ()

# The cluster tests that xmq_scn_cluster runs, and the test cluster they run on. test_cluster.sh is a
# Unix tool - bash, ssh, openssl, pgrep - and goes to every Unix; the
# tests and their load scenario are what xmq_scn_cluster reads anywhere, Windows included, and serve
# as examples: their nodes are our machines, and a test is moved to others by editing its nodes.
# Cluster test files stay JSON; the load scenarios beside them are .scn.
FILE(GLOB XMQ_CLUSTER_TESTS Cluster/*.json Cluster/*.scn)
IF (NOT WIN32)
    INSTALL(PROGRAMS Cluster/test_cluster.sh DESTINATION share/xmq/cluster)
ENDIF ()
INSTALL(FILES ${XMQ_CLUSTER_TESTS} Cluster/README.md DESTINATION share/xmq/cluster)
