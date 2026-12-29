PROJECT(librvth-tests)

# Top-level src directory.
INCLUDE_DIRECTORIES(${CMAKE_CURRENT_SOURCE_DIR}/../..)
INCLUDE_DIRECTORIES(${CMAKE_CURRENT_BINARY_DIR}/../..)

# Sparse write coalescing test.
ADD_EXECUTABLE(SparseWriteTest SparseWriteTest.cpp)
TARGET_LINK_LIBRARIES(SparseWriteTest rvth)
TARGET_LINK_LIBRARIES(SparseWriteTest gtest)
DO_SPLIT_DEBUG(SparseWriteTest)
SET_WINDOWS_SUBSYSTEM(SparseWriteTest CONSOLE)
ADD_TEST(NAME SparseWriteTest COMMAND SparseWriteTest)

# WIA/RVZ struct layout test.
ADD_EXECUTABLE(WiaStructsTest WiaStructsTest.cpp)
TARGET_LINK_LIBRARIES(WiaStructsTest rvth)
TARGET_LINK_LIBRARIES(WiaStructsTest gtest)
DO_SPLIT_DEBUG(WiaStructsTest)
SET_WINDOWS_SUBSYSTEM(WiaStructsTest CONSOLE)
ADD_TEST(NAME WiaStructsTest COMMAND WiaStructsTest)
