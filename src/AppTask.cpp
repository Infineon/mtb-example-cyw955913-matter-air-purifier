/*
 *    Copyright (c) 2021 Project CHIP Authors
 *    Copyright (c) 2024 Infineon Technologies, Inc.
 *    All rights reserved.
 *
 *    Licensed under the Apache License, Version 2.0 (the "License");
 *    you may not use this file except in compliance with the License.
 *    You may obtain a copy of the License at
 *
 *        http://www.apache.org/licenses/LICENSE-2.0
 *
 *    Unless required by applicable law or agreed to in writing, software
 *    distributed under the License is distributed on an "AS IS" BASIS,
 *    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *    See the License for the specific language governing permissions and
 *    limitations under the License.
 */

#include "AppTask.h"
#include "AppConfig.h"
#include "AppEvent.h"
#include "ButtonHandler.h"
#include "LEDWidget.h"
#include <app-common/zap-generated/attributes/Accessors.h>
#include <app-common/zap-generated/cluster-objects.h>

#include <app/clusters/identify-server/identify-server.h>
#include <app/server/Dnssd.h>
#include <app/server/Server.h>
#include <app/util/attribute-storage.h>
#include <assert.h>
#include <credentials/DeviceAttestationCredsProvider.h>
#include <credentials/examples/DeviceAttestationCredsExample.h>
#include <cy_wcm.h>
#include <data-model-providers/codegen/Instance.h>
#include <platform/CHIPDeviceLayer.h>
#include <setup_payload/OnboardingCodesUtil.h>
#include <setup_payload/QRCodeSetupPayloadGenerator.h>
#include <setup_payload/SetupPayload.h>
#include <air-purifier-manager.h>

#include <app/clusters/network-commissioning/network-commissioning.h>
#if CYW955913EVK_01
#include <platform/Infineon/cat5/NetworkCommissioningDriver.h>
#include <platform/Infineon/cat5/FactoryDataProvider.h>
#else
#include <platform/Infineon/PSOC6/NetworkCommissioningDriver.h>
#endif

#include <DeviceInfoProviderImpl.h>
#include <app/clusters/identify-server/identify-server.h>

#if ENABLE_DEVICE_ATTESTATION
#include <DeviceAttestationCredsExampleTrustM.h>
#endif

#if ENABLE_UI
#include "lvgl_support.h"
#endif

/* OTA related includes */
#if CHIP_DEVICE_CONFIG_ENABLE_OTA_REQUESTOR
#if CYW955913EVK_01
#include <platform/Infineon/cat5/OTAImageProcessorImpl.h>
#else
#include <platform/Infineon/PSOC6/OTAImageProcessorImpl.h>
#endif

#include <app/clusters/ota-requestor/DefaultOTARequestor.h>
#include <app/clusters/ota-requestor/DefaultOTARequestorDriver.h>
#include <app/clusters/ota-requestor/DefaultOTARequestorStorage.h>
#include <app/clusters/ota-requestor/BDXDownloader.h>

using chip::BDXDownloader;
using chip::CharSpan;
using chip::DefaultOTARequestor;
using chip::FabricIndex;
using chip::GetRequestorInstance;
using chip::NodeId;
using chip::OTADownloader;
using chip::DeviceLayer::OTAImageProcessorImpl;
using chip::System::Layer;
#endif

using namespace ::chip;
using namespace ::chip::app;
using namespace chip::TLV;
using namespace ::chip::Credentials;
using namespace ::chip::DeviceLayer;
using namespace ::chip::System;

#define FACTORY_RESET_CANCEL_WINDOW_TIMEOUT 5000
#define APP_TASK_STACK_SIZE (4096)
#define APP_TASK_PRIORITY (CY_RTOS_PRIORITY_NORMAL)
#define APP_EVENT_QUEUE_SIZE 10

namespace {

cy_timer_t sFunctionTimer; // app sw timer.

cy_thread_t sAppTaskHandle;
cy_queue_t sAppEventQueue;
#if !ENABLE_UI
LEDWidget sStatusLED;
#endif

bool sIsWiFiStationProvisioned = false;
bool sIsWiFiStationEnabled     = false;
bool sIsWiFiStationConnected   = false;
bool sHaveBLEConnections       = false;

uint64_t appStack[(APP_TASK_STACK_SIZE + sizeof(uint64_t) - 1) / sizeof(uint64_t)];

#if CHIP_DEVICE_CONFIG_ENABLE_OTA_REQUESTOR
DefaultOTARequestor gRequestorCore;
DefaultOTARequestorStorage gRequestorStorage;
DefaultOTARequestorDriver gRequestorUser;
BDXDownloader gDownloader;
OTAImageProcessorImpl gImageProcessor;
#endif

} // namespace

AppTask AppTask::sAppTask;


static chip::DeviceLayer::DeviceInfoProviderImpl gExampleDeviceInfoProvider;
#if CYW955913EVK_01
static chip::DeviceLayer::FactoryDataProvider mFactoryDataProvider;
#endif

namespace {
app::Clusters::NetworkCommissioning::Instance
#if CYW955913EVK_01
    sWiFiNetworkCommissioningInstance(0 /* Endpoint Id */, &(NetworkCommissioning::CYW955913WiFiDriver::GetInstance()));
#else
    sWiFiNetworkCommissioningInstance(0 /* Endpoint Id */, &(NetworkCommissioning::P6WiFiDriver::GetInstance()));
#endif
} // namespace

void NetWorkCommissioningInstInit()
{
    sWiFiNetworkCommissioningInstance.Init();
}

void OnIdentifyStart(Identify *)
{
    ChipLogProgress(Zcl, "OnIdentifyStart");
}

void OnIdentifyStop(Identify *)
{
    ChipLogProgress(Zcl, "OnIdentifyStop");
}

static Identify gIdentify1 = {
    chip::EndpointId{ 1 },
    OnIdentifyStart,
    OnIdentifyStop,
    Clusters::Identify::IdentifyTypeEnum::kNone,
};

CHIP_ERROR AppTask::StartAppTask()
{
    cy_rslt_t result = CY_RSLT_SUCCESS;
    result = cy_rtos_queue_init(&sAppEventQueue, APP_EVENT_QUEUE_SIZE, sizeof(AppEvent));
    if (result != CY_RSLT_SUCCESS)
    {
        INF_LOG("Failed to allocate app event queue");
        appError(APP_ERROR_EVENT_QUEUE_FAILED);
    }
    // Start App task.
    result = cy_rtos_thread_create(&sAppTaskHandle, AppTaskMain,
                                   APP_TASK_NAME, appStack, APP_TASK_STACK_SIZE,
                                   APP_TASK_PRIORITY, (cy_thread_arg_t)NULL);
    return (result != CY_RSLT_SUCCESS) ? APP_ERROR_CREATE_TASK_FAILED : CHIP_NO_ERROR;
}


void DeviceEventCallback(const ChipDeviceEvent * event, intptr_t arg)
{
    switch (event->Type)
    {
        case DeviceEventType::kInternetConnectivityChange:
            // Restart the server whenever an ip address is renewed
            if (event->InternetConnectivityChange.IPv4 == kConnectivity_Established ||
                event->InternetConnectivityChange.IPv6 == kConnectivity_Established)
            {
                chip::app::DnssdServer::Instance().StartServer();
            }
            break;

        case DeviceEventType::kCommissioningComplete:
#if ENABLE_UI
            /* Draw our inital post commissioning screen here */
            GetAppTask().DisplayTriggerUpdate();
#endif
            break;
    }
}

void AppTask::airpurifierMgr_Init()
{

    NetWorkCommissioningInstInit();
    INF_LOG("Current Software Version: %d", CHIP_DEVICE_CONFIG_DEVICE_SOFTWARE_VERSION);

    // Initialise WSTK buttons PB0 and PB1 (including debounce).
    ButtonHandler::Init();

    // Create a sw timer for Function Selection.
    if (cy_rtos_timer_init(&sFunctionTimer, CY_TIMER_TYPE_ONCE,
                           TimerEventHandler, (cy_timer_callback_arg_t)this) != CY_RSLT_SUCCESS)
    {
        INF_LOG("funct timer create failed");
        appError(APP_ERROR_CREATE_TIMER_FAILED);
    }

#if ENABLE_UI
    /*
     * During initialization the air purifier functionality will set a bunch of default values.
     * We want to suppress display updates during this process.
     */

    DisplayInhibitUpdate(true);
#else
    // Initialize LEDs
    sStatusLED.Init(SYSTEM_STATE_LED);
#endif

    ConfigurationMgr().LogDeviceConfig();
    // Users and credentials should be checked once from flash on boot
    // Print setup info
    PrintOnboardingCodes(chip::RendezvousInformationFlag(chip::RendezvousInformationFlag::kBLE));

    chip::app::Clusters::AirPurifierManager::InitInstance(EndpointId(AIR_PURIFIER_ENDPOINT), EndpointId(AIR_QUALITY_SENSOR_ENDPOINT),
                                     EndpointId(TEMPERATURE_SENSOR_ENDPOINT),
                                     EndpointId(RELATIVE_HUMIDITY_SENSOR_ENDPOINT));

    // init air purifier endpoints
    SetParentEndpointForEndpoint(AIR_QUALITY_SENSOR_ENDPOINT, AIR_PURIFIER_ENDPOINT);
    SetParentEndpointForEndpoint(TEMPERATURE_SENSOR_ENDPOINT, AIR_PURIFIER_ENDPOINT);
    SetParentEndpointForEndpoint(RELATIVE_HUMIDITY_SENSOR_ENDPOINT, AIR_PURIFIER_ENDPOINT);

#if ENABLE_UI
    DisplayInhibitUpdate(false);
    if (ConnectivityMgr().IsWiFiStationProvisioned())
    {
        DisplayTriggerUpdate();
    }
    else
    {
        // Create buffer for QR code that can fit max size and null terminator.
        char qrCodeBuffer[chip::QRCodeBasicSetupPayloadGenerator::kMaxQRCodeBase38RepresentationLength + 1];
        chip::MutableCharSpan QRCode(qrCodeBuffer);

        CHIP_ERROR err = GetQRCode(QRCode, chip::RendezvousInformationFlag(chip::RendezvousInformationFlag::kBLE));
        if (err == CHIP_NO_ERROR)
        {
            display_qrcode(qrCodeBuffer);
        }
        else
        {
            INF_LOG("Error generating QRCode");
        }
    }
#endif
}

static void InitServer(intptr_t context)
{
    // Init ZCL Data Model
    static chip::CommonCaseDeviceServerInitParams initParams;
    (void) initParams.InitializeStaticResourcesBeforeServerInit();
    initParams.dataModelProvider = app::CodegenDataModelProviderInstance(initParams.persistentStorageDelegate);
    chip::Server::GetInstance().Init(initParams);

    gExampleDeviceInfoProvider.SetStorageDelegate(&Server::GetInstance().GetPersistentStorage());
    chip::DeviceLayer::SetDeviceInfoProvider(&gExampleDeviceInfoProvider);

#if CYW955913EVK_01
    CHIP_ERROR err = mFactoryDataProvider.Init();
    if (err != CHIP_NO_ERROR)
    {
        ChipLogError(DeviceLayer, "Error initializing FactoryData!");
    }
    SetCommissionableDataProvider(&mFactoryDataProvider);
    SetDeviceInstanceInfoProvider(&mFactoryDataProvider);
#endif

    // Initialize device attestation config
#if ENABLE_DEVICE_ATTESTATION
    SetDeviceAttestationCredentialsProvider(Examples::GetExampleTrustMDACProvider());
#else
#if CYW955913EVK_01
    SetDeviceAttestationCredentialsProvider(&mFactoryDataProvider);
#else
    SetDeviceAttestationCredentialsProvider(Examples::GetExampleDACProvider());
#endif
#endif

#if CHIP_DEVICE_CONFIG_ENABLE_OTA_REQUESTOR
    GetAppTask().InitOTARequestor();
#endif

    GetAppTask().airpurifierMgr_Init();
}

void AppTask::Init()
{
#if CHIP_DEVICE_CONFIG_ENABLE_OTA_REQUESTOR
#if !defined(CYW955913EVK_01)
    int rc = boot_set_confirmed();
    if (rc != 0)
    {
        INF_LOG("boot_set_confirmed failed");
        appError(CHIP_ERROR_WELL_UNINITIALIZED);
    }
#endif
#endif

    // Register our device event callback handler
    PlatformMgr().AddEventHandler(DeviceEventCallback, reinterpret_cast<intptr_t>(nullptr));

    chip::DeviceLayer::PlatformMgr().ScheduleWork(InitServer, reinterpret_cast<intptr_t>(nullptr));
}

void AppTask::AppTaskMain(cy_thread_arg_t arg)
{
    AppEvent event;
    sAppTask.Init();

    while (true)
    {
        cy_rslt_t eventReceived = cy_rtos_queue_get(&sAppEventQueue, &event, CY_RTOS_NEVER_TIMEOUT);
        if (eventReceived == CY_RSLT_SUCCESS)
        {
            sAppTask.DispatchEvent(&event);
        }
        // Collect connectivity and configuration state from the CHIP stack. Because
        // the CHIP event loop is being run in a separate task, the stack must be
        // locked while these values are queried.  However we use a non-blocking
        // lock request (TryLockCHIPStack()) to avoid blocking other UI activities
        // when the CHIP task is busy (e.g. with a long crypto operation).
        if (PlatformMgr().TryLockChipStack())
        {
            sIsWiFiStationEnabled     = ConnectivityMgr().IsWiFiStationEnabled();
            sIsWiFiStationConnected   = ConnectivityMgr().IsWiFiStationConnected();
            sIsWiFiStationProvisioned = ConnectivityMgr().IsWiFiStationProvisioned();
            sHaveBLEConnections       = (ConnectivityMgr().NumBLEConnections() != 0);
            PlatformMgr().UnlockChipStack();
        }

#if !ENABLE_UI
        // Update the status LED if factory reset has not been initiated.
        //
        // If system has "full connectivity", keep the LED On constantly.
        //
        // If thread and service provisioned, but not attached to the thread network
        // yet OR no connectivity to the service OR subscriptions are not fully
        // established THEN blink the LED Off for a short period of time.
        //
        // If the system has ble connection(s) uptill the stage above, THEN blink
        // the LEDs at an even rate of 100ms.
        //
        // Otherwise, blink the LED ON for a very short time.
        if (sAppTask.mFunction != Function::kFactoryReset)
        {
            if (sIsWiFiStationEnabled && sIsWiFiStationProvisioned && !sIsWiFiStationConnected)
            {
                sStatusLED.Blink(950, 50);
            }
            else if (sHaveBLEConnections)
            {
                sStatusLED.Blink(100, 100);
            }
            else
            {
                sStatusLED.Blink(50, 950);
            }
        }
        sStatusLED.Animate();
#endif
    }
}

void AppTask::ButtonEventHandler(uint8_t btnIdx, uint8_t btnAction)
{
    if (btnIdx != APP_FUNCTION_BUTTON_IDX)
    {
        return;
    }

    AppEvent button_event              = {};
    button_event.Type                  = AppEvent::kEventType_Button;
    button_event.ButtonEvent.ButtonIdx = btnIdx;
    button_event.ButtonEvent.Action    = btnAction;

    if (btnIdx == APP_FUNCTION_BUTTON_IDX)
    {
        button_event.Handler = FunctionHandler;
        sAppTask.PostEvent(&button_event);
    }
}

void AppTask::TimerEventHandler(cy_timer_callback_arg_t arg)
{
    AppEvent event;
    event.Type               = AppEvent::kEventType_Timer;
    event.TimerEvent.Context = (void *) arg;
    event.Handler            = FunctionTimerEventHandler;
    sAppTask.PostEvent(&event);
}

void AppTask::FunctionTimerEventHandler(AppEvent * event)
{
    if (event->Type != AppEvent::kEventType_Timer)
    {
        return;
    }

    if (sAppTask.mFunctionTimerActive && sAppTask.mFunction == Function::kFactoryReset)
    {
        // Actually trigger Factory Reset
        sAppTask.mFunction = Function::kNoneSelected;
        chip::Server::GetInstance().ScheduleFactoryReset();
    }
}

void AppTask::FunctionHandler(AppEvent * event)
{
    if (event->ButtonEvent.ButtonIdx != APP_FUNCTION_BUTTON_IDX)
    {
        return;
    }

    if (event->ButtonEvent.Action == APP_BUTTON_PRESSED)
    {
        if (!sAppTask.mFunctionTimerActive && sAppTask.mFunction == Function::kNoneSelected)
        {
            INF_LOG("Factory Reset Triggered. Press button again within %us to cancel.", FACTORY_RESET_CANCEL_WINDOW_TIMEOUT / 1000);
            // Start timer for FACTORY_RESET_CANCEL_WINDOW_TIMEOUT to allow user to
            // cancel, if required.
            sAppTask.StartTimer(FACTORY_RESET_CANCEL_WINDOW_TIMEOUT);

            sAppTask.mFunction = Function::kFactoryReset;

#if !ENABLE_UI
            // Turn off all LEDs before starting blink to make sure blink is
            // co-ordinated.
            sStatusLED.Set(false);
            sStatusLED.Blink(500);
#endif
        }
        else if (sAppTask.mFunctionTimerActive && sAppTask.mFunction == Function::kFactoryReset)
        {

            sAppTask.CancelTimer();

            // Change the function to none selected since factory reset has been
            // canceled.
            sAppTask.mFunction = Function::kNoneSelected;

            INF_LOG("Factory Reset has been Canceled");
        }
    }
}

void AppTask::CancelTimer()
{
    if (cy_rtos_timer_stop(&sFunctionTimer) != CY_RSLT_SUCCESS)
    {
        INF_LOG("app timer stop() failed");
        appError(APP_ERROR_STOP_TIMER_FAILED);
    }

    mFunctionTimerActive = false;
}

void AppTask::StartTimer(uint32_t aTimeoutInMs)
{
    bool state = false;

    cy_rtos_timer_is_running(&sFunctionTimer, &state);
    if (state)
    {
        INF_LOG("app timer already started!");
        CancelTimer();
    }

    // timer is not active, change its period to required value (== restart).
    if (cy_rtos_timer_start(&sFunctionTimer, aTimeoutInMs) != CY_RSLT_SUCCESS)
    {
        INF_LOG("app timer start() failed");
        appError(APP_ERROR_START_TIMER_FAILED);
    }

    mFunctionTimerActive = true;
}

void AppTask::PostEvent(const AppEvent * event)
{
    if (cy_rtos_queue_put(&sAppEventQueue, event, 0) != CY_RSLT_SUCCESS)
    {
        INF_LOG("Failed to post event to app task event queue");
    }
}

void AppTask::DispatchEvent(AppEvent * event)
{
    if (event->Handler)
    {
        event->Handler(event);
    }
    else
    {
        INF_LOG("Event received with no handler. Dropping event.");
    }
}

void AppTask::UpdateCluster(intptr_t context)
{
//    OperationSourceEnum source = OperationSourceEnum::kUnspecified;

}

void AppTask::UpdateClusterState(void)
{
    chip::DeviceLayer::PlatformMgr().ScheduleWork(UpdateCluster, reinterpret_cast<intptr_t>(nullptr));
}

#ifdef COMPONENT_FREERTOS
void vApplicationStackOverflowHook(TaskHandle_t pxTask, char * pcTaskName)
{
    (void) pxTask;

    /* Run time stack overflow checking is performed if
    configCHECK_FOR_STACK_OVERFLOW is defined to 1 or 2.  This hook
    function is called if a stack overflow is detected. */
    printf("ERROR: stack overflow with task %s\r\n", pcTaskName);
}
#endif

#if CHIP_DEVICE_CONFIG_ENABLE_OTA_REQUESTOR
void AppTask::InitOTARequestor()
{
    SetRequestorInstance(&gRequestorCore);
    ConfigurationMgr().StoreSoftwareVersion(CHIP_DEVICE_CONFIG_DEVICE_SOFTWARE_VERSION);
    gRequestorStorage.Init(chip::Server::GetInstance().GetPersistentStorage());
    gRequestorCore.Init(chip::Server::GetInstance(), gRequestorStorage, gRequestorUser, gDownloader);
    gImageProcessor.SetOTADownloader(&gDownloader);
    gDownloader.SetImageProcessorDelegate(&gImageProcessor);

    gRequestorUser.Init(&gRequestorCore, &gImageProcessor);

    INF_LOG("Current Software Version: %u", CHIP_DEVICE_CONFIG_DEVICE_SOFTWARE_VERSION);
    INF_LOG("Current Software Version String: %s", CHIP_DEVICE_CONFIG_DEVICE_SOFTWARE_VERSION_STRING);
}
#endif

#if ENABLE_UI
void AppTask::DisplayTriggerUpdate()
{
    if (mInhibitDisplay)
    {
        mPendingDisplayUpdate = true;
        return;
    }

    /*
     * Perform a display update.
     */

    mPendingDisplayUpdate = false;

    chip::app::Clusters::AirPurifierManager * airPurifierManager = chip::app::Clusters::AirPurifierManager::GetInstance();
    if (airPurifierManager != nullptr)
    {
        uint8_t quality, speed;
        int16_t temperature = airPurifierManager->GetCurrentTemperature();
        DataModel::Nullable<uint8_t> speedSetting = airPurifierManager->GetSpeedSetting();
        if (speedSetting.IsNull())
        {
            speed = 0;
        }
        else
        {
            speed = speedSetting.Value();
        }
        quality = airPurifierManager->GetAirQuality();
        draw_air_purifier_screen(temperature, quality, speed);
    }
}

void AppTask::DisplayInhibitUpdate(bool inhibit)
{
    mInhibitDisplay = inhibit;
}
#endif
