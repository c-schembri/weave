if(WEAVE_FULL_TESTS)
  weave_add_test(weave_tests
    integration/main.cpp integration/runtime.cpp integration/task.cpp integration/task_concurrent.cpp
    integration/cancellation.cpp integration/serve.cpp integration/endpoints.cpp)
  if(WIN32)
    target_sources(weave_tests PRIVATE ${PROJECT_SOURCE_DIR}/development/benchmarks/tests/benchmark_affinity.cpp)
  endif()
  set_target_properties(weave_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
  target_link_libraries(weave_tests PRIVATE weave::tcp weave::runtime)
  target_include_directories(weave_tests PRIVATE "${PROJECT_SOURCE_DIR}/development/testing/support")
  target_include_directories(weave_tests SYSTEM PRIVATE ${asio_SOURCE_DIR}/asio/include)
  target_compile_definitions(weave_tests PRIVATE ASIO_STANDALONE ASIO_NO_EXCEPTIONS)
endif()

if(TARGET weave_udp_tests AND TARGET weave_runtime)
  target_sources(weave_udp_tests PRIVATE integration/udp.cpp)
  target_link_libraries(weave_udp_tests PRIVATE weave::runtime)
  target_include_directories(weave_udp_tests PRIVATE "${PROJECT_SOURCE_DIR}/development/testing/support")
endif()

if(TARGET weave_redis_tests AND TARGET weave_runtime)
  target_sources(weave_redis_tests PRIVATE integration/redis/connection.cpp)
  target_sources(weave_redis_command_tests PRIVATE integration/redis/commands.cpp)
  target_sources(weave_redis_pubsub_tests PRIVATE integration/redis/pubsub.cpp)
  target_sources(weave_redis_cluster_tests PRIVATE integration/redis/cluster.cpp)
  target_sources(weave_redis_sentinel_tests PRIVATE integration/redis/sentinel.cpp)
  target_sources(weave_redis_pool_tests PRIVATE integration/redis/pool.cpp)

  foreach(target IN ITEMS weave_redis_tests weave_redis_command_tests weave_redis_pubsub_tests
      weave_redis_cluster_tests weave_redis_sentinel_tests weave_redis_pool_tests)
    target_link_libraries(${target} PRIVATE weave::runtime)
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/modules/redis/tests")
  endforeach()

  target_sources(weave_redis_live_tests PRIVATE integration/redis/live.cpp)
  target_include_directories(weave_redis_live_tests PRIVATE "${PROJECT_SOURCE_DIR}/modules/redis/tests/live")
  target_link_libraries(weave_redis_live_tests PRIVATE weave::runtime)
  target_compile_definitions(weave_redis_live_tests PRIVATE WEAVE_REDIS_TEST_RUNTIME=1)
endif()

add_test(NAME source_layout_tests COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/layout.py")
set_tests_properties(source_layout_tests PROPERTIES TIMEOUT 30 LABELS "tooling;layout")

if(TARGET weave_tests)
  target_compile_definitions(weave_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0602)
endif()
