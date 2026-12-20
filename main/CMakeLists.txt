idf_component_register(
        SRCS
        "main.cpp"
        "scd41_sensor.cpp"
        "HTTP_request_handler.cpp"
        "HTTP_server.cpp"
        "JSON_parser.cpp"
        "motor_control.cpp"
        "room_data.cpp"
        "MQTT.cpp"
        "store_data.cpp"
        "weather_data.cpp"
        "WiFi_STA.cpp"
        "window_auto.cpp"

        INCLUDE_DIRS "include"

        PRIV_REQUIRES
        # Wi-Fi, networking, storage
        esp_wifi
        esp_netif
        esp_event
        nvs_flash
        spiffs
        esp_system

        # Peripherals
        esp_driver_gpio         # relays, switch inputs

        # Network protocols
        mbedtls                 # OpenWeatherMap HTTPS client + certificate bundle
        esp_https_server        # config web page
        mqtt

        # Sensor (local components/)
        i2cdev
        scd4x

        EMBED_TXTFILES
        "certs/ca.crt"          # CA of the MQTT broker (MQTT.cpp)
        "certs/servercert.pem"  # HTTPS certificate of the config page (HTTP_server.cpp)
        "certs/prvtkey.pem"     # its private key, keep it secret
)

spiffs_create_partition_image(storage data FLASH_IN_PROJECT)
