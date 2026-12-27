# Cc1101

CC1101 radio driver. All configuration is done via KConfig.

## Requirements

Only ESP-IDF framework is required: 
* esp_driver_spi 
* esp_driver_gpio 
* esp_driver_rmt 
* esp_hal_gpio 
* esp_hw_support esp_timer

## Build Instructions

Add all the esp-ash-components as a git submodule of your project

## Current Status

Still work in progress, but is completely running. All bugs 
could be reported to try to improve it.

## Performance



## Caveats

### To be developped



## Usage and Examples

```h
#pragma once

#include <string>

#include "cc1101.h"


// Main class used for testing only
class Main final
{

public:
    Main();

    void run(void);
    void setup(void);
    void onRaw(const std::vector<int32_t>& timings);
   
private:
    Cc1101*         _com   = nullptr;
    static DeviceDatas _deviceDatas;  // data structure for all the device datas

}; // Main Class 
```

```cpp

#include "main.h"

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"


#include <esp_log.h>

static const char *TAG = "MainApp";

namespace
{

} // namespace

Main App;


Main::Main()
{
    // Setting the log level for each module
    esp_log_level_set("MainApp", ESP_LOG_VERBOSE);  // Put verbose to check available stack
    esp_log_level_set("CC1101", ESP_LOG_VERBOSE);

}


void Main::setup(void)
{
    ESP_LOGI(TAG,"---------- Starting App V0.1----------");

    _com = new Cc1101();
    ESP_ERROR_CHECK(_com->init());
    ESP_ERROR_CHECK(_com->loadRadioProfile());

    _com->registerRawCallback(&Main::onRaw, this);
    ESP_ERROR_CHECK(_com->startRawRx());
    ESP_ERROR_CHECK(_com->startRawTx());
    ESP_ERROR_CHECK(_com->beginRx());

}

void Main::onRaw(const std::vector<int32_t>& timings)
{
    // ESPHome `on_raw` of the prototype: recognise the CasaFan frame and log the 6 bit
    // address (bit2, bit4, bit6, bit10, bit12, bit14) + the full 31 bit frame.
    std::string fullBits;
    std::string reason;
    const std::string address = casafan_try_decode(timings, &fullBits, &reason);
    if (!address.empty()) {
        ESP_LOGI("casafan", "Recognized CasaFan frame - address: %s  (full bits: %s)",
                 address.c_str(), fullBits.c_str());
    } else {
        ESP_LOGD("casafan", "Raw frame not recognized: %s", reason.c_str());
    }
}


void Main::run(void)
{
    
    vTaskDelay(pdMS_TO_TICKS(2000)); // let time to reset watchdog
}




extern "C" void app_main(void)
{
    App.setup();

    while (true)
    {
        App.run();
    }    

    //should not reach here
}



```

## Changes

### New in version 0.0.0


## Credits


