# For faster build times, only compile 'main' and its direct/transitive dependencies
set(COMPONENTS main)

cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(sample_project_cpp)
