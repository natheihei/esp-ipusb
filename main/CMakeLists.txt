idf_component_register(SRCS "main.c" "net.c" "usbh.c" "usbip.c"
                       INCLUDE_DIRS ".")

idf_component_get_property(usb_dir espressif__usb COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${usb_dir}/private_include")

target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=hcd_pipe_alloc"
    "-Wl,--wrap=hcd_pipe_free"
    "-Wl,--wrap=usb_dwc_hal_chan_activate"
    "-Wl,--wrap=usb_dwc_hal_chan_request_halt"
)
