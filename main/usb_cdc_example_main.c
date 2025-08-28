#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_err.h"
#include "driver/uart.h"
#include "usb/usb_host.h"
#include "usb/cdc_acm_host.h"

#define TAG "USB_UART_BRIDGE"

// USB VID & PID (根据你的 USB 串口设备修改)
#define EXAMPLE_USB_DEVICE_VID 0x303A
#define EXAMPLE_USB_DEVICE_PID 0x4001
#define EXAMPLE_USB_DEVICE_DUAL_PID 0x4002

// UART 配置
#define UART_PORT_NUM      UART_NUM_0
#define UART_BAUD_RATE     115200
#define UART_TX_PIN        43
#define UART_RX_PIN        44

#define USB_TO_UART_TASK_STACK 4096
#define UART_TO_USB_TASK_STACK 4096

#define EXAMPLE_OUT_BUF_SIZE 512
#define EXAMPLE_IN_BUF_SIZE  512

static SemaphoreHandle_t device_disconnected_sem;
static cdc_acm_dev_hdl_t cdc_dev = NULL;
static usb_device_desc_t *usb_dev_desc = NULL;

// USB → UART
static void handle_rx(const uint8_t *data, size_t data_len, void *user_arg)
{
    if (data_len > 0) {
        uart_write_bytes(UART_PORT_NUM, (const char *)data, data_len);
    }
}

// USB 事件回调
static void handle_event(const cdc_acm_host_dev_event_data_t *event, void *user_arg)
{
    ESP_LOGI(TAG, "get use event type: %d", event->type);
    switch (event->type) {
        // case CDC_ACM_HOST_NETWORK_CONNECTION:
        //     ESP_LOGI(TAG, "USB CDC Device Connected");
        //     cdc_dev = event->data.cdc_hdl;
        //     // cdc_dev_global = event->cdc_hdl;  // 保存设备句柄
        //     xSemaphoreGive(device_disconnected_sem);
        //     break;
        case CDC_ACM_HOST_DEVICE_DISCONNECTED:
            ESP_LOGW(TAG, "USB device disconnected");
            ESP_ERROR_CHECK(cdc_acm_host_close(event->data.cdc_hdl));
            usb_dev_desc = NULL;
            cdc_dev = NULL;
            xSemaphoreGive(device_disconnected_sem);
            break;
        case CDC_ACM_HOST_ERROR:
            ESP_LOGE(TAG, "USB device error");
            break;
        default:
            ESP_LOGI(TAG, "USB event: %d", event->type);
            break;
    }
}

// UART → USB 任务
static void uart_to_usb_task(void *arg)
{
    uint8_t data[256];
    while (1) {
        int len = uart_read_bytes(UART_PORT_NUM, data, sizeof(data), pdMS_TO_TICKS(10));
        if (len > 0 && cdc_dev) {
            // uart_write_bytes(UART_PORT_NUM, data, sizeof(data));
            esp_err_t err = cdc_acm_host_data_tx_blocking(cdc_dev, data, len, 1000);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "USB TX failed: %s", esp_err_to_name(err));
            }
        }
    }
}

static void usb_lib_task(void *arg)
{
    while (1) {
        uint32_t event_flags;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
    }
}

void new_device_callback(usb_device_handle_t new_dev_handle)
{
    ESP_LOGI(TAG, "new device in");
    // cdc_dev = new_dev_handle;

    esp_err_t err = usb_host_get_device_descriptor(new_dev_handle, &usb_dev_desc);
    if (ESP_OK == err) {
        ESP_LOGI(TAG, "detect new device vid[0x%04X], pid[0x%04X]", usb_dev_desc->idVendor, usb_dev_desc->idProduct);
    }

    // cdc_acm_host_desc_print(cdc_dev);
    // cdc_acm_line_coding_t line_coding = {
    //     .dwDTERate = 115200,
    //     .bCharFormat = 0, // 1 stop bit
    //     .bParityType = 0, // None
    //     .bDataBits = 8
    // };
    // ESP_ERROR_CHECK(cdc_acm_host_line_coding_set(cdc_dev, &line_coding));
    // ESP_ERROR_CHECK(cdc_acm_host_set_control_line_state(cdc_dev, true, false));

}

void app_main(void)
{
    device_disconnected_sem = xSemaphoreCreateBinary();
    assert(device_disconnected_sem);

    // 初始化 UART
    uart_config_t uart_config = {
        .baud_rate = UART_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE
    };
    uart_driver_install(UART_PORT_NUM, 2048, 2048, 0, NULL, 0);
    uart_param_config(UART_PORT_NUM, &uart_config);
    uart_set_pin(UART_PORT_NUM, UART_TX_PIN, UART_RX_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);

    // 安装 USB Host
    ESP_LOGI(TAG, "Installing USB Host");
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    ESP_ERROR_CHECK(usb_host_install(&host_config));

    // 创建 USB Host 事件任务
    xTaskCreate(usb_lib_task, "usb_lib", 4096, NULL, 10, NULL);

    // 安装 CDC-ACM 驱动
    ESP_ERROR_CHECK(cdc_acm_host_install(NULL));

    cdc_acm_host_register_new_dev_callback(new_device_callback);

    // 创建 UART → USB 任务
    xTaskCreate(uart_to_usb_task, "uart_to_usb", UART_TO_USB_TASK_STACK, NULL, 8, NULL);

    const cdc_acm_host_device_config_t dev_config = {
        .connection_timeout_ms = 1000,
        .out_buffer_size = EXAMPLE_OUT_BUF_SIZE,
        .in_buffer_size = EXAMPLE_IN_BUF_SIZE,
        .user_arg = NULL,
        .event_cb = handle_event,
        .data_cb = handle_rx
    };

    while (1) {
        ESP_LOGI(TAG, "Wait for the device plug in");
        if (usb_dev_desc) {
            esp_err_t err = cdc_acm_host_open(usb_dev_desc->idVendor, usb_dev_desc->idProduct, 0, &dev_config, &cdc_dev);
            if (ESP_OK != err) {
                ESP_LOGE(TAG, "Open usb device vid[0x%04X] pid[0x%04X]", usb_dev_desc->idVendor, usb_dev_desc->idProduct);
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
        
        if (!cdc_dev) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        // ESP_LOGI(TAG, "USB CDC device connected");

        // // 设置波特率（示例：115200 8N1）
        cdc_acm_line_coding_t line_coding = {
            .dwDTERate = 115200,
            .bCharFormat = 0, // 1 stop bit
            .bParityType = 0, // None
            .bDataBits = 8
        };
        ESP_ERROR_CHECK(cdc_acm_host_line_coding_set(cdc_dev, &line_coding));
        ESP_ERROR_CHECK(cdc_acm_host_set_control_line_state(cdc_dev, true, false));

        // 等待断开
        xSemaphoreTake(device_disconnected_sem, portMAX_DELAY);
        usb_dev_desc = NULL;
        cdc_dev = NULL;
    }
}
