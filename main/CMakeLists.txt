idf_component_register(
    SRCS "main.c" "analyzer.c" "capture.c" "pcap.c" "ui.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES aic8800 esp_board_manager gen_bmgr_codes gc4023 esp_timer fatfs esp_driver_gpio)
