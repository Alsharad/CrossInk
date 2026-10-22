add_executable(CustomHttpHeadersTest
  CustomHttpHeadersTest.cpp
)

target_include_directories(CustomHttpHeadersTest PRIVATE
  ${REPO_ROOT}/src/network
)

target_link_libraries(CustomHttpHeadersTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(CustomHttpHeadersTest)
