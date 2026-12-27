set(SOURCES cc1101.cpp)

idf_component_register(SRCS ${SOURCES}
                    INCLUDE_DIRS include
                    REQUIRES esp_driver_spi esp_driver_gpio esp_driver_rmt esp_hal_gpio esp_hw_support esp_timer)
