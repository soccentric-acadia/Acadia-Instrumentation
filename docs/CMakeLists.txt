# docs — generated interface reference (REQ §14: generated so it cannot drift)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(DOCS_OUT "${CMAKE_BINARY_DIR}/generated/docs/interface.md")
add_custom_target(gen_docs ALL
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/docs/docgen.py "${DOCS_OUT}"
  DEPENDS ${CMAKE_SOURCE_DIR}/docs/docgen.py ${PROTO_FILES_ALL}
  COMMENT "Generating interface reference from protos and schemas"
  VERBATIM)
# The reference is generated into the build dir (never the source tree, which
# would dirty the working tree on every build) and installed with the docs.
# check-docs fails the build when the committed copy has drifted.
install(FILES "${DOCS_OUT}" DESTINATION "${CMAKE_INSTALL_DOCDIR}" OPTIONAL)
add_custom_target(check-docs
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/docs/docgen.py "${CMAKE_BINARY_DIR}/generated/docs/interface.check.md"
  COMMAND ${CMAKE_COMMAND} -E compare_files "${CMAKE_BINARY_DIR}/generated/docs/interface.check.md" "${CMAKE_SOURCE_DIR}/docs/interface.md"
  COMMENT "Checking committed docs/interface.md is up to date"
  VERBATIM)
