/*
 * STM32F411 (Black Pill) + HAL: ADC + DMA demo
 *
 * ADC1 continuously scans three channels:
 *   - potentiometer on PA1
 *   - internal temperature sensor
 *   - internal reference voltage (VREFINT)
 *
 * DMA2 copies every result into a circular buffer without the CPU.
 * The CPU is interrupted only when half of the buffer is full: it processes
 * that half while DMA keeps filling the other one.
 * The log is sent to the UART by DMA too (PA2 = TX, 115200 8N1).
 */

#include "stm32f4xx_hal.h"
#include <stdbool.h>
#include <stdio.h>

#define CHANNELS 3 /* pot, temperature, VREFINT */
#define FRAMES_PER_HALF 32
#define ADC_BUF_LEN (2 * FRAMES_PER_HALF * CHANNELS)
#define LOG_PERIOD_MS 1000U

/* Factory calibration values, measured at VDDA = 3.3 V */
#define VREFINT_CAL (*(const uint16_t *)0x1FFF7A2A)
#define TS_CAL_30C (*(const uint16_t *)0x1FFF7A2C)
#define TS_CAL_110C (*(const uint16_t *)0x1FFF7A2E)

ADC_HandleTypeDef hadc1;
DMA_HandleTypeDef hdma_adc1;
UART_HandleTypeDef huart2;
DMA_HandleTypeDef hdma_usart2_tx;

static uint16_t adc_buf[ADC_BUF_LEN]; /* written by DMA */
static volatile bool half_ready = false;
static volatile bool full_ready = false;
static volatile uint32_t adc_errors = 0;

static char log_buf[160]; /* read by DMA */

void Error_Handler(void);

/* ====================== init ====================== */

static void GPIO_Init(void)
{
    __HAL_RCC_GPIOA_CLK_ENABLE();

    GPIO_InitTypeDef g = {0};

    /* PA1: analog input (potentiometer) */
    g.Pin = GPIO_PIN_1;
    g.Mode = GPIO_MODE_ANALOG;
    g.Pull = GPIO_NOPULL;
    HAL_GPIO_Init(GPIOA, &g);

    /* PA2: USART2 TX */
    g.Pin = GPIO_PIN_2;
    g.Mode = GPIO_MODE_AF_PP;
    g.Pull = GPIO_PULLUP;
    g.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    g.Alternate = GPIO_AF7_USART2;
    HAL_GPIO_Init(GPIOA, &g);
}

static void DMA_Init(void)
{
    __HAL_RCC_DMA1_CLK_ENABLE();
    __HAL_RCC_DMA2_CLK_ENABLE();

    hdma_adc1.Instance = DMA2_Stream0;
    hdma_adc1.Init.Channel = DMA_CHANNEL_0;
    hdma_adc1.Init.Direction = DMA_PERIPH_TO_MEMORY;
    hdma_adc1.Init.PeriphInc = DMA_PINC_DISABLE;
    hdma_adc1.Init.MemInc = DMA_MINC_ENABLE;
    hdma_adc1.Init.PeriphDataAlignment = DMA_PDATAALIGN_HALFWORD;
    hdma_adc1.Init.MemDataAlignment = DMA_MDATAALIGN_HALFWORD;
    hdma_adc1.Init.Mode = DMA_CIRCULAR;
    hdma_adc1.Init.Priority = DMA_PRIORITY_HIGH;
    hdma_adc1.Init.FIFOMode = DMA_FIFOMODE_DISABLE;

    if (HAL_DMA_Init(&hdma_adc1) != HAL_OK)
    {
        Error_Handler();
    }
    __HAL_LINKDMA(&hadc1, DMA_Handle, hdma_adc1);

    hdma_usart2_tx.Instance = DMA1_Stream6;
    hdma_usart2_tx.Init.Channel = DMA_CHANNEL_4;
    hdma_usart2_tx.Init.Direction = DMA_MEMORY_TO_PERIPH;
    hdma_usart2_tx.Init.PeriphInc = DMA_PINC_DISABLE;
    hdma_usart2_tx.Init.MemInc = DMA_MINC_ENABLE;
    hdma_usart2_tx.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
    hdma_usart2_tx.Init.MemDataAlignment = DMA_MDATAALIGN_BYTE;
    hdma_usart2_tx.Init.Mode = DMA_NORMAL;
    hdma_usart2_tx.Init.Priority = DMA_PRIORITY_LOW;
    hdma_usart2_tx.Init.FIFOMode = DMA_FIFOMODE_DISABLE;

    if (HAL_DMA_Init(&hdma_usart2_tx) != HAL_OK)
    {
        Error_Handler();
    }
    __HAL_LINKDMA(&huart2, hdmatx, hdma_usart2_tx);

    HAL_NVIC_SetPriority(DMA2_Stream0_IRQn, 1, 0);
    HAL_NVIC_EnableIRQ(DMA2_Stream0_IRQn);
    HAL_NVIC_SetPriority(DMA1_Stream6_IRQn, 2, 0);
    HAL_NVIC_EnableIRQ(DMA1_Stream6_IRQn);
}

static void UART2_Init(void)
{
    __HAL_RCC_USART2_CLK_ENABLE();

    huart2.Instance = USART2;
    huart2.Init.BaudRate = 115200;
    huart2.Init.WordLength = UART_WORDLENGTH_8B;
    huart2.Init.StopBits = UART_STOPBITS_1;
    huart2.Init.Parity = UART_PARITY_NONE;
    huart2.Init.Mode = UART_MODE_TX;
    huart2.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    huart2.Init.OverSampling = UART_OVERSAMPLING_16;
    if (HAL_UART_Init(&huart2) != HAL_OK)
    {
        Error_Handler();
    }

    HAL_NVIC_SetPriority(USART2_IRQn, 2, 0);
    HAL_NVIC_EnableIRQ(USART2_IRQn);
}

static void add_channel(uint32_t channel, uint32_t rank)
{
    ADC_ChannelConfTypeDef c = {0};
    c.Channel = channel;
    c.Rank = rank;
    c.SamplingTime = ADC_SAMPLETIME_480CYCLES; /* internal sensors need >= 10 us */
    if (HAL_ADC_ConfigChannel(&hadc1, &c) != HAL_OK)
    {
        Error_Handler();
    }
}

static void ADC1_Init(void)
{
    __HAL_RCC_ADC1_CLK_ENABLE();

    hadc1.Instance = ADC1;
    hadc1.Init.ClockPrescaler = ADC_CLOCK_SYNC_PCLK_DIV4; /* 16 MHz / 4 = 4 MHz */
    hadc1.Init.Resolution = ADC_RESOLUTION_12B;
    hadc1.Init.DataAlign = ADC_DATAALIGN_RIGHT;
    hadc1.Init.ScanConvMode = ENABLE;       /* all channels one after another */
    hadc1.Init.ContinuousConvMode = ENABLE; /* never stop */
    hadc1.Init.DiscontinuousConvMode = DISABLE;
    hadc1.Init.ExternalTrigConvEdge = ADC_EXTERNALTRIGCONVEDGE_NONE;
    hadc1.Init.ExternalTrigConv = ADC_SOFTWARE_START;
    hadc1.Init.NbrOfConversion = CHANNELS;
    hadc1.Init.DMAContinuousRequests = ENABLE; /* needed for circular DMA */
    hadc1.Init.EOCSelection = ADC_EOC_SEQ_CONV;
    if (HAL_ADC_Init(&hadc1) != HAL_OK)
    {
        Error_Handler();
    }

    add_channel(ADC_CHANNEL_1, 1);
    add_channel(ADC_CHANNEL_TEMPSENSOR, 2);
    add_channel(ADC_CHANNEL_VREFINT, 3);

    HAL_NVIC_SetPriority(ADC_IRQn, 1, 0); /* overrun errors */
    HAL_NVIC_EnableIRQ(ADC_IRQn);
}

/* ====================== processing ====================== */

static uint32_t sum[CHANNELS];
static uint32_t frames = 0;

/* Adds one half of the buffer to the running sums */
static void process_half(const uint16_t *p)
{
    for (uint32_t i = 0; i < FRAMES_PER_HALF; i++)
    {
        for (uint32_t ch = 0 ; ch < CHANNELS; ch++)
        {
            sum[ch] += *p++;
        }
    }
    frames += FRAMES_PER_HALF;
}

static void log_values(void)
{
    if (frames == 0 || huart2.gState != HAL_UART_STATE_READY)
    {
        return;
    }

    uint32_t pot = sum[0] / frames;
    uint32_t ts = sum[1] / frames;
    uint32_t vref = sum[2] / frames;
    if (vref == 0)
    {
        return;
    }

    /* the real supply voltage, calculated from the internal reference */
    uint32_t vdda_mv = 3300UL * VREFINT_CAL / vref;
    uint32_t pot_mv = pot * vdda_mv / 4095UL;
    uint32_t pot_percent = pot * 100UL / 4095UL;

    /* temperature in 0.1 C, raw value rescaled to 3.3 V first */
    int32_t ts_33 = (int32_t)(ts * vdda_mv / 3300UL);
    int32_t t10 = 300 + (ts_33 - TS_CAL_30C) * 800 / (TS_CAL_110C - TS_CAL_30C);
    int32_t t_abs = t10 < 0 ? -t10 : t10;

    int len = snprintf(log_buf, sizeof(log_buf),
                       "POT raw=%4lu %3lu%% %lu mV | TEMP %s%ld.%ld C | VDDA %lu mV | VREF raw=%lu | frames=%lu errors=%lu\r\n",
                       (unsigned long)pot, (unsigned long)pot_percent, (unsigned long)pot_mv,
                       t10 < 0 ? "-" : "", (long)(t_abs / 10), (long)(t_abs % 10),
                       (unsigned long)vdda_mv, (unsigned long)vref,
                       (unsigned long)frames, (unsigned long)adc_errors);

    HAL_UART_Transmit_DMA(&huart2, (uint8_t *)log_buf, (uint16_t)len);

    sum[0] = sum[1] = sum[2] = 0;
    frames = 0;
}

/* ====================== main ====================== */

int main(void)
{
    HAL_Init();
    GPIO_Init();
    DMA_Init(); /* before the peripherals that use it */
    UART2_Init();
    ADC1_Init();

    /* start once, DMA does the rest */
    HAL_ADC_Start_DMA(&hadc1, (uint32_t *)adc_buf, ADC_BUF_LEN);

    uint32_t last_log = HAL_GetTick();

    while (1)
    {
        if (half_ready)
        {
            half_ready = false;
            process_half(&adc_buf[0]);
        }
        if (full_ready)
        {
            full_ready = false;
            process_half(&adc_buf[ADC_BUF_LEN / 2]);
        }
        if (HAL_GetTick() - last_log >= LOG_PERIOD_MS)
        {
            last_log += LOG_PERIOD_MS;
            log_values();
        }
        __WFI(); /* sleep until the next interrupt */
    }
}

/* ====================== interrupts ====================== */

#ifdef __cplusplus
extern "C"
{
#endif
    void SysTick_Handler(void)
    {
        HAL_IncTick();
    }

    void DMA2_Stream0_IRQHandler(void)
    {
        HAL_DMA_IRQHandler(&hdma_adc1);
    }

    void DMA1_Stream6_IRQHandler(void)
    {
        HAL_DMA_IRQHandler(&hdma_usart2_tx);
    }

    void USART2_IRQHandler(void)
    {
        HAL_UART_IRQHandler(&huart2);
    }

    void ADC_IRQHandler(void)
    {
        HAL_ADC_IRQHandler(&hadc1);
    }

    /* first half of the buffer is ready */
    void HAL_ADC_ConvHalfCpltCallback(ADC_HandleTypeDef *hadc)
    {
        if (hadc->Instance == ADC1)
        {
            half_ready = true;
        }
    }

    /* second half of the buffer is ready */
    void HAL_ADC_ConvCpltCallback(ADC_HandleTypeDef *hadc)
    {
        if (hadc->Instance == ADC1)
        {
            full_ready = true;
        }
    }

    void HAL_ADC_ErrorCallback(ADC_HandleTypeDef *hadc)
    {
        if (hadc->Instance == ADC1)
        {
            adc_errors++;
            HAL_ADC_Stop_DMA(hadc);
            HAL_ADC_Start_DMA(hadc, (uint32_t *)adc_buf, ADC_BUF_LEN);
        }
    }
#ifdef __cplusplus
}
#endif

void Error_Handler(void)
{
    __disable_irq();
    while (1)
    {
    }
}