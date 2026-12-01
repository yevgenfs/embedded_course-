#include "stm32f4xx_hal.h"
#include <stdbool.h>
#include <stdio.h>

/* ---------- pins ---------- */
#define SERVO_PORT GPIOA
#define SERVO_PIN GPIO_PIN_1 /* TIM2_CH2, AF1 */
#define ENC_PORT GPIOB
#define ENC_A_PIN GPIO_PIN_6 /* TIM4_CH1, AF2 */
#define ENC_B_PIN GPIO_PIN_7 /* TIM4_CH2, AF2 */
/* USART2: PA2 = TX, PA3 = RX (AF7) */

/* ---------- servo PWM: 50 Hz, pulse in microseconds ---------- */
#define SERVO_FREQ_HZ 50U
#define TIM_TICK_HZ 1000000U /* 16 MHz / PSC 16 = 1 MHz -> 1 tick = 1 us */
#define PWM_PSC 16U
#define PWM_ARR (TIM_TICK_HZ / SERVO_FREQ_HZ - 1U) /* 20 ms */

#define SERVO_MIN_US 500U  /* pulse for 0 deg   */
#define SERVO_MAX_US 2400U /* pulse for 180 deg */
#define SERVO_MAX_ANGLE 180

/* ---------- encoder ---------- */
#define ENC_COUNTS_PER_DETENT 4 /* EC11: 4 counts per click (use 2 if it skips) */
#define ENC_DEG_PER_DETENT 5    /* servo degrees per click */

/* ---------- globals ---------- */
TIM_HandleTypeDef htim2;
TIM_HandleTypeDef htim4;
UART_HandleTypeDef huart2;

static int g_angle = SERVO_MAX_ANGLE / 2;

/* UART RX (filled in interrupt) */
static uint8_t rx_byte;
static volatile int rx_num = 0;
static volatile bool rx_has_digit = false;
static volatile int uart_angle = -1; /* -1 = nothing received */

/* UART TX (sent in interrupt) */
static uint8_t tx_buf[64];

/* ---------- init ---------- */

static void GPIO_Init(void)
{
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();

    GPIO_InitTypeDef g = {0};

    /* Servo PWM output */
    g.Pin = SERVO_PIN;
    g.Mode = GPIO_MODE_AF_PP;
    g.Pull = GPIO_NOPULL;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    g.Alternate = GPIO_AF1_TIM2;
    HAL_GPIO_Init(SERVO_PORT, &g);

    /* USART2 TX (PA2) + RX (PA3) */
    g.Pin = GPIO_PIN_2 | GPIO_PIN_3;
    g.Mode = GPIO_MODE_AF_PP;
    g.Pull = GPIO_PULLUP;
    g.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    g.Alternate = GPIO_AF7_USART2;
    HAL_GPIO_Init(GPIOA, &g);

    /* Encoder A/B */
    g.Pin = ENC_A_PIN | ENC_B_PIN;
    g.Mode = GPIO_MODE_AF_PP;
    g.Pull = GPIO_PULLUP;
    g.Speed = GPIO_SPEED_FREQ_LOW;
    g.Alternate = GPIO_AF2_TIM4;
    HAL_GPIO_Init(ENC_PORT, &g);
}

static void UART2_Init(void)
{
    __HAL_RCC_USART2_CLK_ENABLE();

    huart2.Instance = USART2;
    huart2.Init.BaudRate = 115200;
    huart2.Init.WordLength = UART_WORDLENGTH_8B;
    huart2.Init.StopBits = UART_STOPBITS_1;
    huart2.Init.Parity = UART_PARITY_NONE;
    huart2.Init.Mode = UART_MODE_TX_RX;
    huart2.Init.OverSampling = UART_OVERSAMPLING_16;
    huart2.Init.HwFlowCtl = UART_HWCONTROL_NONE;

    HAL_UART_Init(&huart2);

    HAL_NVIC_SetPriority(USART2_IRQn, 1, 0);
    HAL_NVIC_EnableIRQ(USART2_IRQn);

    HAL_UART_Receive_IT(&huart2, &rx_byte, 1);
}

static void TIM2_Init(void)
{
    __HAL_RCC_TIM2_CLK_ENABLE();

    htim2.Instance = TIM2;
    htim2.Init.Prescaler = PWM_PSC - 1;
    htim2.Init.CounterMode = TIM_COUNTERMODE_UP;
    htim2.Init.Period = PWM_ARR;
    htim2.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
    htim2.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
    HAL_TIM_PWM_Init(&htim2);

    TIM_OC_InitTypeDef oc = {0};
    oc.OCMode = TIM_OCMODE_PWM1;
    oc.Pulse = (SERVO_MIN_US + SERVO_MAX_US) / 2U;
    oc.OCPolarity = TIM_OCPOLARITY_HIGH;
    oc.OCFastMode = DISABLE;
    HAL_TIM_PWM_ConfigChannel(&htim2, &oc, TIM_CHANNEL_2);

    HAL_TIM_PWM_Start(&htim2, TIM_CHANNEL_2);
}

static void TIM4_Encoder_Init(void)
{
    __HAL_RCC_TIM4_CLK_ENABLE();

    htim4.Instance = TIM4;
    htim4.Init.Prescaler = 0;
    htim4.Init.CounterMode = TIM_COUNTERMODE_UP;
    htim4.Init.Period = 0xFFFF;
    htim4.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
    htim4.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;

    TIM_Encoder_InitTypeDef e = {0};
    e.EncoderMode = TIM_ENCODERMODE_TI12;
    e.IC1Polarity = TIM_ICPOLARITY_RISING;
    e.IC1Selection = TIM_ICSELECTION_DIRECTTI;
    e.IC1Prescaler = TIM_ICPSC_DIV1;
    e.IC1Filter = 15;
    e.IC2Polarity = TIM_ICPOLARITY_RISING;
    e.IC2Selection = TIM_ICSELECTION_DIRECTTI;
    e.IC2Prescaler = TIM_ICPSC_DIV1;
    e.IC2Filter = 15;

    HAL_TIM_Encoder_Init(&htim4, &e);
    HAL_TIM_Encoder_Start(&htim4, TIM_CHANNEL_ALL);
}

/* Set servo angle 0..180 deg */
static void set_angle(int angle)
{
    if (angle < 0)
    {
        angle = 0;
    }
    if (angle > SERVO_MAX_ANGLE)
    {
        angle = SERVO_MAX_ANGLE;
    }
    g_angle = angle;

    uint32_t pulse_us = SERVO_MIN_US +
                        ((SERVO_MAX_US - SERVO_MIN_US) * (uint32_t)angle) / SERVO_MAX_ANGLE;
    __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_2, pulse_us);
}

void Error_Handler(void);

int main(void)
{
    HAL_Init();
    GPIO_Init();
    UART2_Init();
    TIM2_Init();
    TIM4_Encoder_Init();

    setvbuf(stdout, NULL, _IONBF, 0);

    uint16_t last_cnt = (uint16_t)__HAL_TIM_GET_COUNTER(&htim4);
    int enc_accum = 0;
    int last_angle = -1;

    printf("Send angle 0-180 + Enter, or turn the encoder\r\n");

    while (1)
    {
        /* angle received over UART */
        if (uart_angle >= 0)
        {
            set_angle(uart_angle);
            uart_angle = -1;
            enc_accum = 0;
        }

        /* encoder */
        uint16_t cnt = (uint16_t)__HAL_TIM_GET_COUNTER(&htim4);
        enc_accum += (int16_t)(uint16_t)(cnt - last_cnt);
        last_cnt = cnt;

        while (enc_accum >= ENC_COUNTS_PER_DETENT)
        {
            enc_accum -= ENC_COUNTS_PER_DETENT;
            set_angle(g_angle + ENC_DEG_PER_DETENT);
        }
        while (enc_accum <= -ENC_COUNTS_PER_DETENT)
        {
            enc_accum += ENC_COUNTS_PER_DETENT;
            set_angle(g_angle - ENC_DEG_PER_DETENT);
        }

        if (g_angle != last_angle)
        {
            last_angle = g_angle;
            printf("angle=%3d deg\r\n", g_angle);
        }

        HAL_Delay(5);
    }
}

#ifdef __cplusplus
extern "C"
{
#endif
    void SysTick_Handler(void)
    {
        HAL_IncTick();
    }

    void USART2_IRQHandler(void)
    {
        HAL_UART_IRQHandler(&huart2);
    }

    /* one byte received: collect digits, Enter = angle is complete */
    void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
    {
        if (USART2 == huart->Instance)
        {
            if (rx_byte >= '0' && rx_byte <= '9')
            {
                rx_num = rx_num * 10 + (rx_byte - '0');
                rx_has_digit = true;
            }
            else if (rx_byte == '\r' || rx_byte == '\n')
            {
                if (rx_has_digit)
                {
                    uart_angle = rx_num;
                }
                rx_num = 0;
                rx_has_digit = false;
            }

            HAL_UART_Receive_IT(&huart2, &rx_byte, 1);
        }
    }

    /* after an error (e.g. overrun) restart receiving */
    void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
    {
        if (USART2 == huart->Instance)
        {
            HAL_UART_Receive_IT(&huart2, &rx_byte, 1);
        }
    }

    /* printf -> UART in interrupt mode (waits only if previous send is still running) */
    int _write(int fd, char *ptr, int len)
    {
        (void)fd;
        int sent = 0;

        while (sent < len)
        {
            int n = len - sent;
            if (n > (int)sizeof(tx_buf))
            {
                n = (int)sizeof(tx_buf);
            }

            while (huart2.gState != HAL_UART_STATE_READY)
            {
            }
            for (int i = 0; i < n; i++)
            {
                tx_buf[i] = (uint8_t)ptr[sent + i];
            }
            HAL_UART_Transmit_IT(&huart2, tx_buf, (uint16_t)n);
            sent += n;
        }
        return len;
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
