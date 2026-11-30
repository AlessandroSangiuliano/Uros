# uart_irq_model — uart.so's interrupt handler against a model of the 16550,
# judged on the build machine (#1034).
#
# 🔑 A HOST test, for pci_bar_test's reason (#427): the windows it asks about
# are microseconds long, and no boot opens them on purpose.  uart.c itself is
# compiled into it, against stand-ins for the Mach calls it makes (mock/), so
# the device_io_port_read and device_io_port_write it reaches its chip with
# are answered by the model.  See uart_irq_model.c.
#
# It opts out of the tree-wide -ffreestanding as pci_bar_test does, and is
# built for both ABIs, as uart.so is.  mock/ comes BEFORE the include path the
# tree puts first for every target, ${CMAKE_SOURCE_DIR}/uapi, whose
# <mach/message.h> and <mach/thread_switch.h> are the target's.
get_directory_property(_uros_dir_opts COMPILE_OPTIONS)
list(REMOVE_ITEM _uros_dir_opts -ffreestanding)
set_directory_properties(PROPERTIES COMPILE_OPTIONS "${_uros_dir_opts}")

foreach(abi 32 64)
  add_executable(uart_irq_model_m${abi} uart_irq_model.c)

  target_compile_options(uart_irq_model_m${abi} PRIVATE -std=gnu11 -m${abi}
                         -pthread)
  target_link_options(uart_irq_model_m${abi} PRIVATE -m${abi} -pthread)

  target_include_directories(uart_irq_model_m${abi} BEFORE PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/mock
    ${CMAKE_SOURCE_DIR}/src/servers/char_server
  )

  set_target_properties(uart_irq_model_m${abi} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools"
  )

  add_test(NAME uart_irq_model_m${abi}
           COMMAND $<TARGET_FILE:uart_irq_model_m${abi}>)
endforeach()
