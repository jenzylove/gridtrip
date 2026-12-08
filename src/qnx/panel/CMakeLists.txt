# gt-panel: front panel HTTP server. Builds for QNX, and on the host with
# -DGT_BUILD_PANEL_HOST=ON for development against plain files.
add_executable(gt-panel gt_panel.c)
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
  target_link_libraries(gt-panel socket slog2)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(gt-panel Threads::Threads)
endif()
install(TARGETS gt-panel RUNTIME DESTINATION bin)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/web/ DESTINATION www)
