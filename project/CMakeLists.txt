cmake_minimum_required(VERSION 3.24)
project(Demo CXX)
include_directories(include third_party/include)
target_include_directories(demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
