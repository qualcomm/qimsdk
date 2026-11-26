set(TEST_TARGET "qimsdk_demo_product_counting")

add_executable(${TEST_TARGET}
  main.cc
)

find_package(PkgConfig)

# Resolve required cairo library from pkg-config.
pkg_check_modules(CAIRO REQUIRED cairo)

target_include_directories(${TEST_TARGET} PRIVATE
  ${GST_INCLUDE_DIRS}
)

target_link_libraries(${TEST_TARGET} PRIVATE
  qimsdk-app-builder
  ${GST_LIBRARIES}
  ${CAIRO_LIBRARIES}
)

install(
  TARGETS ${TEST_TARGET}
  RUNTIME DESTINATION ${QIMSDK_BINDIR}
  PERMISSIONS OWNER_EXECUTE OWNER_WRITE OWNER_READ
              GROUP_EXECUTE GROUP_READ
              WORLD_EXECUTE WORLD_READ
)
