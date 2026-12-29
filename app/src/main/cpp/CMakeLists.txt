cmake_minimum_required(VERSION 3.22.1)
project("norecall")

add_library(norecall SHARED norecall.cpp)
target_link_libraries(norecall log dl)
