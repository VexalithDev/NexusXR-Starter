cmake_minimum_required(VERSION 3.20)
project(NexusWorld CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Vulkan REQUIRED)
find_package(OpenXR REQUIRED)
find_package(glm REQUIRED)

add_executable(nexus_world main.cpp)
target_link_libraries(nexus_world PRIVATE Vulkan::Vulkan OpenXR::openxr_loader glm::glm)
