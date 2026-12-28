if(CONFIG_NICE_VIEW_LIFE)
  zephyr_library_include_directories(${CMAKE_SOURCE_DIR}/include)
  zephyr_library_sources(status_screen.c)
endif()
