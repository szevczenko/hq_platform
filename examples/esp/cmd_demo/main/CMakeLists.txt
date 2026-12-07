idf_component_register(
  SRCS ${CMAKE_CURRENT_LIST_DIR}/../../../common/cmd_demo.c
  INCLUDE_DIRS .
  REQUIRES hq_cmd hq_osal
)