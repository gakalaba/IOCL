add_subdirectory(common)
add_subdirectory(retwis)
add_subdirectory(micro)

file(GLOB SourceFiles "${CMAKE_CURRENT_SOURCE_DIR}/*.cc")

add_executable(benchmark ${SourceFiles})
target_include_directories(benchmark PUBLIC ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR})
target_link_libraries(benchmark BenchmarkCommon BenchmarkRetwis BenchmarkMicro StoreStrong Common)

add_executable(ycsb_adapter ycsb/adapter.cc)
target_include_directories(ycsb_adapter PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR})
target_link_libraries(ycsb_adapter StoreStrong Common)
