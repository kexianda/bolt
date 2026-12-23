bolt_add_library(bolt_tuple TupleLayout.cpp TupleSegment.cpp TuplesFile.cpp)
target_link_libraries(
  bolt_tuple
  PUBLIC
    bolt_vector
    bolt_memory_bm
)

if(BOLT_BUILD_TESTING)
  add_executable(bolt_tuple_test tests/TupleTest.cpp)
  target_link_libraries(bolt_tuple_test PRIVATE bolt_gtest_main)
  add_test(NAME bolt_tuple_test COMMAND bolt_tuple_test)
endif()
