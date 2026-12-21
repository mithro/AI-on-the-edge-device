#include "statusled.h"

#include <sys/types.h>
#include <sys/stat.h>
#include "driver/gpio.h"

#include "ClassLogFile.h"
#include "../../include/defines.h"

// define `gpio_pad_select_gpip` for newer versions of IDF
#if (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(4, 3, 0))
#include "esp_rom_gpio.h"
#define gpio_pad_select_gpio esp_rom_gpio_pad_select_gpio
#endif

static const char* TAG = "STATUSLED";

// Handle of the LED task, NULL while no LED task exists (also read by CCamera::LEDOnOff)
TaskHandle_t xHandle_task_StatusLED = NULL;

// Request handling (all fields below are guarded by s_ledMux):
// - Finite requests are queued (FIFO, a request equal to one already queued is dropped, when full
//   the oldest is dropped) and each is shown completely (2 rounds), so a code raised while another
//   code blinks is shown afterwards instead of being lost.
// - An infinite request is a lasting state (latest infinite request wins). It is shown whenever no
//   finite request is queued and is interrupted at once by any new request; it resumes after the
//   queued finite requests. StatusLEDOff() clears the queue and the infinite request.
#define STATUSLED_QUEUE_LEN 4

static portMUX_TYPE s_ledMux = portMUX_INITIALIZER_UNLOCKED;
static StatusLEDData s_queue[STATUSLED_QUEUE_LEN];
static int s_queueHead = 0;
static int s_queueCount = 0;
static StatusLEDData s_infinite = {};
static bool s_hasInfinite = false;
static bool s_runningInfinite = false; // LED task currently shows the infinite request
static bool s_abort = false;           // abort the request the LED task currently shows
static bool s_taskAlive = false;       // LED task exists or is being created


static bool sameRequest(const StatusLEDData &a, const StatusLEDData &b)
{
	return a.iSourceBlinkCnt == b.iSourceBlinkCnt && a.iCodeBlinkCnt == b.iCodeBlinkCnt &&
		   a.iBlinkTime == b.iBlinkTime && a.bInfinite == b.bInfinite;
}


// Wait _ms, return early with true if the current request got aborted
static bool ledWait(int _ms)
{
	TickType_t start = xTaskGetTickCount();
	TickType_t total = _ms / portTICK_PERIOD_MS;

	for (;;) {
		taskENTER_CRITICAL(&s_ledMux);
		bool abort = s_abort;
		taskEXIT_CRITICAL(&s_ledMux);
		if (abort)
			return true;

		TickType_t elapsed = xTaskGetTickCount() - start;
		if (elapsed >= total)
			return false;
		ulTaskNotifyTake(pdTRUE, total - elapsed); // woken early by StatusLED() / StatusLEDOff()
	}
}


// Show one request, return false if it got aborted
static bool ledBlink(const StatusLEDData &_req, int _rounds)
{
	for (int i = 0; i < _rounds; ++i)
	{
		for (int j = 0; j < _req.iSourceBlinkCnt; ++j)
		{
			gpio_set_level(BLINK_GPIO, 0);
			if (ledWait(_req.iBlinkTime)) return false;
			gpio_set_level(BLINK_GPIO, 1);
			if (ledWait(_req.iBlinkTime)) return false;
		}

		if (ledWait(500)) return false;	// Delay between module code and error code

		for (int j = 0; j < _req.iCodeBlinkCnt; ++j)
		{
			gpio_set_level(BLINK_GPIO, 0);
			if (ledWait(_req.iBlinkTime)) return false;
			gpio_set_level(BLINK_GPIO, 1);
			if (ledWait(_req.iBlinkTime)) return false;
		}
		if (ledWait(1500)) return false;	// Delay to signal new round
	}
	return true;
}


void task_StatusLED(void *pvParameter)
{
	bool bIdleWaited = false;

	gpio_pad_select_gpio(BLINK_GPIO); // Init the GPIO
	gpio_set_direction(BLINK_GPIO, GPIO_MODE_OUTPUT); // Set the GPIO as a push/pull output
	gpio_set_level(BLINK_GPIO, 1);// LED off

	for (;;)
	{
		StatusLEDData req = {};
		bool bHaveRequest = false;
		bool bInfinite = false;

		taskENTER_CRITICAL(&s_ledMux);
		s_abort = false;
		if (s_queueCount > 0) {
			req = s_queue[s_queueHead];
			s_queueHead = (s_queueHead + 1) % STATUSLED_QUEUE_LEN;
			s_queueCount--;
			bHaveRequest = true;
		}
		else if (s_hasInfinite) {
			req = s_infinite;
			bHaveRequest = true;
			bInfinite = true;
		}
		else if (bIdleWaited) {
			// Nothing to show for a while: delete task to save memory
			s_taskAlive = false;
			s_runningInfinite = false;
			xHandle_task_StatusLED = NULL;
			taskEXIT_CRITICAL(&s_ledMux);
			vTaskDelete(NULL);
			return; // not reached
		}
		s_runningInfinite = bInfinite;
		taskEXIT_CRITICAL(&s_ledMux);

		if (!bHaveRequest) {
			// Wait for an upcoming request otherwise continue and delete task to save memory
			ulTaskNotifyTake(pdTRUE, 10000 / portTICK_PERIOD_MS);
			bIdleWaited = true;
			continue;
		}
		bIdleWaited = false;

		gpio_set_level(BLINK_GPIO, 1);// LED off
		ledBlink(req, bInfinite ? 1 : 2); // Infinite: one round, then look for new requests and repeat
		gpio_set_level(BLINK_GPIO, 1);// LED off (also after an abort)
	}
}


void StatusLED(StatusLedSource _eSource, int _iCode, bool _bInfinite)
{
	StatusLEDData req = {};
	req.iSourceBlinkCnt = _eSource;
	req.iCodeBlinkCnt = _iCode;
	req.iBlinkTime = (_eSource == AP_OR_OTA) ? 350 : 250;
	req.bInfinite = _bInfinite;

	bool bCreateTask = false;
	TaskHandle_t xWake = NULL;

	taskENTER_CRITICAL(&s_ledMux);
	if (_bInfinite) {
		s_infinite = req;
		s_hasInfinite = true;
	}
	else {
		bool bQueued = false;
		for (int i = 0; i < s_queueCount; ++i) {
			if (sameRequest(s_queue[(s_queueHead + i) % STATUSLED_QUEUE_LEN], req)) {
				bQueued = true; // Requests with high frequency (e.g. WiFi reconnects) are shown once
				break;
			}
		}
		if (!bQueued) {
			if (s_queueCount == STATUSLED_QUEUE_LEN) { // full: drop the oldest
				s_queueHead = (s_queueHead + 1) % STATUSLED_QUEUE_LEN;
				s_queueCount--;
			}
			s_queue[(s_queueHead + s_queueCount) % STATUSLED_QUEUE_LEN] = req;
			s_queueCount++;
		}
	}

	if (s_runningInfinite) // a lasting state is shown: show the new request at once
		s_abort = true;

	if (!s_taskAlive) {
		s_taskAlive = true;
		bCreateTask = true;
	}
	else {
		xWake = xHandle_task_StatusLED; // NULL while the task is being created: it reads the queue on start
	}
	taskEXIT_CRITICAL(&s_ledMux);

	if (bCreateTask) {
		BaseType_t xReturned = xTaskCreate(&task_StatusLED, "task_StatusLED", 1280, NULL, tskIDLE_PRIORITY+1, &xHandle_task_StatusLED);
		if (xReturned != pdPASS)
		{
			taskENTER_CRITICAL(&s_ledMux);
			xHandle_task_StatusLED = NULL;
			s_taskAlive = false; // a later request tries again
			taskEXIT_CRITICAL(&s_ledMux);
			LogFile.WriteToFile(ESP_LOG_ERROR, TAG, "task_StatusLED failed to create");
			LogFile.WriteHeapInfo("task_StatusLED failed");
		}
	}
	else if (xWake) {
		xTaskNotifyGive(xWake);
	}
}


void StatusLEDOff(void)
{
	TaskHandle_t xWake = NULL;

	// Stop blinking: drop all requests and abort the shown one. The LED task stays alive
	// (deleted by itself when idle), so it is never deleted while it holds the lock.
	taskENTER_CRITICAL(&s_ledMux);
	s_queueCount = 0;
	s_hasInfinite = false;
	s_abort = true;
	xWake = xHandle_task_StatusLED;
	taskEXIT_CRITICAL(&s_ledMux);

	if (xWake)
		xTaskNotifyGive(xWake);

	gpio_pad_select_gpio(BLINK_GPIO); // Init the GPIO
	gpio_set_direction(BLINK_GPIO, GPIO_MODE_OUTPUT); // Set the GPIO as a push/pull output
	gpio_set_level(BLINK_GPIO, 1);// LED off
}
