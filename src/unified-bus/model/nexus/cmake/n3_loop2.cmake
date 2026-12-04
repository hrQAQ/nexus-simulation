list(APPEND nexus_sources model/nexus/ub-nexus-loop2-direct-cnp.cc)
list(APPEND nexus_headers model/nexus/ub-nexus-loop2-direct-cnp.h)
list(APPEND nexus_test_sources test/ub-nexus-loop2-test.cc)

# Wave-1 builds without N1. When its fragment arrives, rebuild Loop-2 with the topology adapter.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/model/nexus/ub-nexus-topo-table.h")
  set_property(SOURCE model/nexus/ub-nexus-loop2-direct-cnp.cc APPEND PROPERTY
               COMPILE_DEFINITIONS NS3_NEXUS_LOOP2_HAS_TOPO_TABLE)
endif()
