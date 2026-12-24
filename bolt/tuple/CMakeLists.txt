bolt_add_library(bolt_tuple TupleComplex.cpp TupleLayout.cpp TupleSegment.cpp TupleRowWriter.cpp TuplesFile.cpp)
target_link_libraries(
  bolt_tuple
  PUBLIC
    bolt_vector
    bolt_memory_bm
    $<TARGET_NAME_IF_EXISTS:bolt_thrustjit>
)

if(BOLT_BUILD_TESTING)
  add_executable(bolt_tuple_test tests/TupleTest.cpp)
  target_link_libraries(bolt_tuple_test PRIVATE bolt_gtest_main)
  if(BOLT_ENABLE_PRESTO_FUNCTIONS)
    target_compile_definitions(bolt_tuple_test PRIVATE BOLT_TUPLE_TEST_PRESTO_TYPES)
  endif()
  add_test(NAME bolt_tuple_test COMMAND bolt_tuple_test)
endif()

if(BOLT_BUILD_BENCHMARKS AND ENABLE_BOLT_JIT)
  add_executable(bolt_tuple_append_benchmark benchmarks/TupleAppendBenchmark.cpp)
  target_link_libraries(bolt_tuple_append_benchmark PRIVATE bolt_testutils)
endif()
