/*
  thread
  Repository: https://github.com/akira215/esp-ash-components
  License: GNU GENERAL PUBLIC LICENSE Version 3, 29 June 2007
  Author: Akira Shimahara
*/

#include <string>
#include <functional>
#include "esp_event.h"
#include "esp_openthread.h"
#include "esp_openthread_types.h"
#include "openthread/instance.h"
#include "openthread/thread.h"


#pragma once


class Thread
{
public:
    /// @brief attribute update callback type 
    using threadCallback_t = std::function<void(esp_openthread_event_t)>;      // event_id

    enum class Ip6Kind : uint8_t {
        MeshLocalEid,  ///< fd<mesh-prefix>::<IID> — routable in the mesh / from the border router (default)
        OnMeshGlobal,  ///< SLAAC/DHCPv6 address from the border router on-mesh prefix, if any
        Any            ///< OnMeshGlobal if present, else MeshLocalEid
    };

private:
    otInstance* _instance    = nullptr;

    std::vector<threadCallback_t>   _eventHandlers;
    TaskHandle_t _otaTask = nullptr;

public:
    Thread();
    
    void init();
    void startOtaTask();
    otInstance* getOtInstance() { return _instance; }

    /// @brief register attribute update handler for this attribute.
    /// Update handler shall be type eventCallback_t : 
    /// void(int msg_id, std::string topic, std::string data)
    /// @param func pointer to the method ex: &Main::eventHandler
    /// @param instance instance of the object for this handler (ex: this)
    template<typename C, typename... Args>
    void registerHandler(void (C::* func)(Args...), C* instance){
        _eventHandlers.push_back([instance, func](Args&&... args) {
            (instance->*func)(std::forward<Args>(args)...);
        });
    }

    void callEventHandlers(esp_openthread_event_t event_id) {
        for (const auto& handler : _eventHandlers) {
            handler(event_id);
        }
    }

    /// @brief Device IPv6 address as text (RFC 5952 compressed, no zone id).
    /// @return the address, or an empty string when it is not available
    ///         (stack not initialised, no such address, OT lock not acquired).
    std::string getIpv6(Ip6Kind kind = Ip6Kind::MeshLocalEid);

private:
    static void thread_event_handler(void* arg, esp_event_base_t event_base, 
                                                    int32_t event_id, void* event_data);
    
    static size_t hex_string_to_bytes(const char *hex, uint8_t *bytes, size_t max_len);

    static void thread_loop_task(void *aContext);

    static void thread_ota_task(void *pvParameters);
    static void ota_rollback_verify_task(void *pvParameters);

}; // Thread Class
