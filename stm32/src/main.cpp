#include <stdio.h>
#include <string.h>
#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"

#define USE_MUTEX     1      /* 0 = UART без захисту, рядки перемішаються */
#define STACK_WORDS   256    /* у СЛОВАХ (1 слово = 4 B). Спробуйте 64 -> спрацює overflow hook */
#define WORK_MS       10     /* імітація корисної роботи в циклі */
#define CHUNK_BYTES   4      /* UART шле шматками, щоб збільшити вікно для колізій */

#define LED_PORT        GPIOC
#define LED_EXT_PIN     GPIO_PIN_14   /* PC14, active high -> канал 0 аналізатора */
#define LED_BOARD_PIN   GPIO_PIN_13   /* PC13, active low  -> канал 1 аналізатора */

static UART_HandleTypeDef huart2;
static SemaphoreHandle_t  uartMutex;

extern "C"
{
    void xPortSysTickHandler(void);

    /* One SysTick serves both HAL (HAL_IncTick) and FreeRTOS */
    void SysTick_Handler(void)
    {
        HAL_IncTick();
        if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED)
        {
            xPortSysTickHandler();
        }
    }

    /* Стек задачі переповнився: швидке миготіння PC14 */
    void vApplicationStackOverflowHook(TaskHandle_t t, char *name)
    {
        (void)t; (void)name;
        taskDISABLE_INTERRUPTS();
        for (;;)
        {
            HAL_GPIO_TogglePin(LED_PORT, LED_EXT_PIN);
            for (volatile uint32_t i = 0; i < 300000; i++) {}
        }
    }

    void HAL_UART_MspInit(UART_HandleTypeDef *h)
    {
        if (h->Instance == USART2)
        {
            GPIO_InitTypeDef g = {0};
            __HAL_RCC_GPIOA_CLK_ENABLE();
            __HAL_RCC_USART2_CLK_ENABLE();
            g.Pin       = GPIO_PIN_2;               /* PA2 = USART2 TX */
            g.Mode      = GPIO_MODE_AF_PP;
            g.Pull      = GPIO_NOPULL;
            g.Speed     = GPIO_SPEED_FREQ_LOW;
            g.Alternate = GPIO_AF7_USART2;
            HAL_GPIO_Init(GPIOA, &g);
        }
    }
}

static void Gpio_Init(void)
{
    GPIO_InitTypeDef g = {0};

    __HAL_RCC_GPIOC_CLK_ENABLE();

    HAL_GPIO_WritePin(LED_PORT, LED_EXT_PIN, GPIO_PIN_RESET);   /* off */
    HAL_GPIO_WritePin(LED_PORT, LED_BOARD_PIN, GPIO_PIN_SET);   /* off (active low) */

    g.Pin   = LED_EXT_PIN | LED_BOARD_PIN;
    g.Mode  = GPIO_MODE_OUTPUT_PP;
    g.Pull  = GPIO_NOPULL;
    g.Speed = GPIO_SPEED_FREQ_HIGH;
    HAL_GPIO_Init(LED_PORT, &g);
}

static void Uart_Init(void)
{
    huart2.Instance          = USART2;
    huart2.Init.BaudRate     = 115200;
    huart2.Init.WordLength   = UART_WORDLENGTH_8B;
    huart2.Init.StopBits     = UART_STOPBITS_1;
    huart2.Init.Parity       = UART_PARITY_NONE;
    huart2.Init.Mode         = UART_MODE_TX;
    huart2.Init.HwFlowCtl    = UART_HWCONTROL_NONE;
    huart2.Init.OverSampling = UART_OVERSAMPLING_16;
    HAL_UART_Init(&huart2);
}

/* Навмисно "повільний" вивід: шматки по CHUNK_BYTES, між ними vTaskDelay(1).
   Без м'ютекса інша задача встигне втрутитись посеред рядка. */
static void uart_write_slow(const char *s)
{
    size_t len = strlen(s);
    while (len)
    {
        size_t n = (len > CHUNK_BYTES) ? CHUNK_BYTES : len;
        HAL_UART_Transmit(&huart2, (uint8_t *)s, (uint16_t)n, 100);
        s   += n;
        len -= n;
        if (len) vTaskDelay(1);
    }
}

/* Лог з ім'ям задачі (pcName з xTaskCreate), під м'ютексом */
static void log_cycle(uint32_t n, uint32_t period_ms)
{
    char buf[96];

    snprintf(buf, sizeof buf, "[%s] #%lu period=%lu ms stack_free=%u words\r\n",
             pcTaskGetName(NULL),
             (unsigned long)n,
             (unsigned long)period_ms,
             (unsigned)uxTaskGetStackHighWaterMark(NULL));

#if USE_MUTEX
    xSemaphoreTake(uartMutex, portMAX_DELAY);
#endif
    uart_write_slow(buf);
#if USE_MUTEX
    xSemaphoreGive(uartMutex);
#endif
}

static void busy_ms(uint32_t ms)
{
    uint32_t t = HAL_GetTick();
    while ((HAL_GetTick() - t) < ms) {}
}

/* Task 1: external LED, vTaskDelay(500): затримка ПІСЛЯ роботи, період дрейфує */
static void TaskLedExt(void *arg)
{
    (void)arg;
    uint32_t   n = 0;
    TickType_t prev = xTaskGetTickCount();

    for (;;)
    {
        TickType_t now = xTaskGetTickCount();
        uint32_t period = (uint32_t)(now - prev);   /* реальний період, мс */
        prev = now;

        HAL_GPIO_TogglePin(LED_PORT, LED_EXT_PIN);  /* фронт для аналізатора */
        busy_ms(WORK_MS);
        log_cycle(n++, period);

        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

/* Task 2: onboard LED, vTaskDelayUntil(100): рівно 100 мс між стартами циклів */
static void TaskLedBoard(void *arg)
{
    (void)arg;
    uint32_t   n = 0;
    TickType_t prev = xTaskGetTickCount();
    TickType_t wake = prev;                          /* опорна точка */

    for (;;)
    {
        TickType_t now = xTaskGetTickCount();
        uint32_t period = (uint32_t)(now - prev);
        prev = now;

        HAL_GPIO_TogglePin(LED_PORT, LED_BOARD_PIN);
        busy_ms(WORK_MS);
        log_cycle(n++, period);

        vTaskDelayUntil(&wake, pdMS_TO_TICKS(100));
    }
}

int main(void)
{
    HAL_Init();    /* also sets NVIC priority grouping 4, which FreeRTOS requires */
    Gpio_Init();
    Uart_Init();

    uartMutex = xSemaphoreCreateMutex();
    if (uartMutex == NULL) { while (1) {} }

    if (xTaskCreate(TaskLedExt,   "ledExt",   STACK_WORDS, NULL, 1, NULL) != pdPASS) { while (1) {} }
    if (xTaskCreate(TaskLedBoard, "ledBoard", STACK_WORDS, NULL, 1, NULL) != pdPASS) { while (1) {} }

    vTaskStartScheduler();   /* never returns */

    while (1) {}
}