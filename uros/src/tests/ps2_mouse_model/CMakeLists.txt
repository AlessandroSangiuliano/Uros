# ps2_mouse_model -- ps2_mouse.so's packets, attach and detach against a model
# of the 8042 and of a mouse, judged on the build machine (#1042).
#
# 🔑 A HOST test, for uart_irq_model's reason (#1034): what it asks no boot
# under qemu puts to the module.  ps2_mouse.c itself is compiled into it,
# against the stand-ins for the Mach calls uart_irq_model has in its mock/,
# which come BEFORE the include path the tree puts first, ${CMAKE_SOURCE_DIR}/
# uapi; the model answers the calls.  See ps2_mouse_model.c.
#
# It opts out of the tree-wide -ffreestanding as uart_irq_model does, and is
# built for both ABIs, as ps2_mouse.so is.
get_directory_property(_uros_dir_opts COMPILE_OPTIONS)
list(REMOVE_ITEM _uros_dir_opts -ffreestanding)
set_directory_properties(PROPERTIES COMPILE_OPTIONS "${_uros_dir_opts}")

foreach(abi 32 64)
  add_executable(ps2_mouse_model_m${abi} ps2_mouse_model.c)

  target_compile_options(ps2_mouse_model_m${abi} PRIVATE -std=gnu11 -m${abi})
  target_link_options(ps2_mouse_model_m${abi} PRIVATE -m${abi})

  target_include_directories(ps2_mouse_model_m${abi} BEFORE PRIVATE
    ${CMAKE_SOURCE_DIR}/src/tests/uart_irq_model/mock
    ${CMAKE_SOURCE_DIR}/src/servers/char_server
  )

  set_target_properties(ps2_mouse_model_m${abi} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools"
  )

  add_test(NAME ps2_mouse_model_m${abi}
           COMMAND $<TARGET_FILE:ps2_mouse_model_m${abi}>)
endforeach()
