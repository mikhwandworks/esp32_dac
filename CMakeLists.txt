cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

if(NOT (IDF_VERSION_MAJOR EQUAL 6 AND IDF_VERSION_MINOR EQUAL 1))
    message(WARNING "Tested with ESP-IDF v6.1 (detected ${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}). "
                    "The vendored components/bt component targets ESP-IDF v6.1.")
endif()

project(esp32_wrover_pcm5102_a2dp)
