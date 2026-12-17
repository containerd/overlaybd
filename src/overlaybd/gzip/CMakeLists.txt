file(GLOB SOURCE_GZIP "*.cpp")

add_library(gzip_lib STATIC ${SOURCE_GZIP})
target_include_directories(gzip_lib PUBLIC
    ${PHOTON_INCLUDE_DIR}
)
target_link_libraries(gzip_lib photon_static checksum_lib)

# if(BUILD_TESTING)
#   add_subdirectory(test)
# endif()

if(BUILD_TESTING)
    include_directories($ENV{GTEST}/googletest/include)
    link_directories($ENV{GTEST}/lib)

    add_executable(indexed_gzip_test test/indexed_test.cpp)
    target_include_directories(indexed_gzip_test PUBLIC ${PHOTON_INCLUDE_DIR})
    target_link_libraries(indexed_gzip_test gtest pthread photon_static
        gzip_lib gzindex_lib)
    add_test(
        NAME indexed_gzip_test
        COMMAND ${EXECUTABLE_OUTPUT_PATH}/indexed_gzip_test
    )
endif()
