#include "stm32f4xx_hal.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* ---------- pins ----------
 * USART2: PA2 = TX, PA3 = RX (AF7)
 * I2C1:   PB6 = SCL, PB7 = SDA (AF4)
 */

/* ---------- settings ---------- */
#define I2C_SPEED_HZ 100000U
#define I2C_FIRST_ADDR 0x08U /* 0x00-0x07 are reserved */
#define I2C_LAST_ADDR 0x77U  /* 0x78-0x7F are reserved */
#define I2C_PROBE_TIMEOUT_MS 20U

#define CMD_BUF_LEN 32
#define CMD_SCAN "i2c-scan"

/* ---------- globals ---------- */
UART_HandleTypeDef huart2;
I2C_HandleTypeDef hi2c1;

/* UART RX (filled in interrupt) */
static uint8_t rx_byte;
static char cmd_buf[CMD_BUF_LEN];
static uint8_t cmd_len = 0;
static char cmd_ready[CMD_BUF_LEN]; /* finished line, parsed in main */
static volatile bool cmd_pending = false;

/* UART TX (sent in interrupt) */
static uint8_t tx_buf[64];

/* I2C probe result (set in interrupt) */
static volatile bool i2c_done = false;
static volatile bool i2c_ack = false;

/* ---------- init ---------- */

static void GPIO_Init(void)
{
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();

    GPIO_InitTypeDef g = {0};

    /* USART2 TX (PA2) + RX (PA3) */
    g.Pin = GPIO_PIN_2 | GPIO_PIN_3;
    g.Mode = GPIO_MODE_AF_PP;
    g.Pull = GPIO_PULLUP;
    g.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    g.Alternate = GPIO_AF7_USART2;
    HAL_GPIO_Init(GPIOA, &g);

    /* I2C1 SCL (PB6) + SDA (PB7), open-drain.
       Use external 4.7k pull-ups; the internal ones are only a fallback. */
    g.Pin = GPIO_PIN_6 | GPIO_PIN_7;
    g.Mode = GPIO_MODE_AF_OD;
    g.Pull = GPIO_PULLUP;
    g.Speed = GPIO_SPEED_FREQ_HIGH;
    g.Alternate = GPIO_AF4_I2C1;
    HAL_GPIO_Init(GPIOB, &g);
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
    huart2.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    huart2.Init.OverSampling = UART_OVERSAMPLING_16;
    HAL_UART_Init(&huart2);

    HAL_NVIC_SetPriority(USART2_IRQn, 1, 0);
    HAL_NVIC_EnableIRQ(USART2_IRQn);

    HAL_UART_Receive_IT(&huart2, &rx_byte, 1); /* start receiving */
}

static void I2C1_Init(void)
{
    __HAL_RCC_I2C1_CLK_ENABLE();
    hi2c1.Instance = I2C1;
    hi2c1.Init.ClockSpeed = I2C_SPEED_HZ;
    hi2c1.Init.DutyCycle = I2C_DUTYCYCLE_2;
    hi2c1.Init.OwnAddress1 = 0;
    hi2c1.Init.OwnAddress2 = 0;
    hi2c1.Init.AddressingMode = I2C_ADDRESSINGMODE_7BIT;
    hi2c1.Init.DualAddressMode = I2C_DUALADDRESS_DISABLE;
    hi2c1.Init.GeneralCallMode = I2C_GENERALCALL_DISABLE;
    hi2c1.Init.NoStretchMode = I2C_NOSTRETCH_DISABLE;

    HAL_I2C_Init(&hi2c1);

    HAL_NVIC_SetPriority(I2C1_EV_IRQn, 2, 0);
    HAL_NVIC_EnableIRQ(I2C1_EV_IRQn);

    HAL_NVIC_SetPriority(I2C1_ER_IRQn, 2, 0);
    HAL_NVIC_EnableIRQ(I2C1_ER_IRQn);
}

/* ---------- I2C scanner ---------- */

/* Probe one address: send START + address + STOP with no data.
   ACK -> TxCplt callback, NACK -> Error callback (AF).
   Returns true if a device answered. */
static bool i2c_probe(uint8_t addr)
{
    i2c_done = false;
    i2c_ack = false;

    if (HAL_I2C_Master_Transmit_IT(&hi2c1, (uint16_t)(addr << 1), NULL, 0) != HAL_OK)
    {
        /* bus busy / stuck: reset the peripheral */
        HAL_I2C_DeInit(&hi2c1);
        HAL_I2C_Init(&hi2c1);
        return false;
    }

    uint32_t start = HAL_GetTick();

    while (!i2c_done)
    {
        if ((HAL_GetTick() - start) > I2C_PROBE_TIMEOUT_MS)
        {
            HAL_I2C_DeInit(&hi2c1);
            HAL_I2C_Init(&hi2c1);
            return false;
        }
    }

    return i2c_ack;
}

static void i2c_scan(void)
{
    int found = 0;

    printf("Scanning I2C1 (0x%02X-0x%02X)...\r\n", I2C_FIRST_ADDR, I2C_LAST_ADDR);

    for (uint8_t addr = I2C_FIRST_ADDR; addr <= I2C_LAST_ADDR; addr++)
    {
        if (i2c_probe(addr))
        {
            found++;
            printf("found device at 0x%02X \n", addr);
        }
    }

    if (found == 0)
    {
        printf("No I2C devices found (check wiring and pull-ups)\r\n");
    }
    else
    {
        printf("Done, %d device(s) found\r\n", found);
    }
}

void Error_Handler(void);

int main(void)
{
    HAL_Init();
    GPIO_Init();
    UART2_Init();
    I2C1_Init();

    setvbuf(stdout, NULL, _IONBF, 0);

    printf("Type \"" CMD_SCAN "\" + Enter to scan the I2C bus\r\n");

    while (1)
    {
        if (cmd_pending)
        {
            if (strcmp(cmd_ready, CMD_SCAN) == 0)
            {
                i2c_scan();
            }
            else
            {
                printf("Unknown command: %s\r\n", cmd_ready);
            }
            cmd_pending = false;
        }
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

    void I2C1_EV_IRQHandler(void)
    {
        HAL_I2C_EV_IRQHandler(&hi2c1);
    }

    void I2C1_ER_IRQHandler(void)
    {
        HAL_I2C_ER_IRQHandler(&hi2c1);
    }

    /* address was ACKed */
    void HAL_I2C_MasterTxCpltCallback(I2C_HandleTypeDef *hi2c)
    {
        if (hi2c->Instance == I2C1)
        {
            i2c_ack = true;
            i2c_done = true;
        }
    }

    /* address was NACKed (AF) or another bus error */
    void HAL_I2C_ErrorCallback(I2C_HandleTypeDef *hi2c)
    {
        if (hi2c->Instance == I2C1)
        {
            i2c_ack = false;
            i2c_done = true;
        }
    }

    /* one byte received: collect a line, Enter = command is complete */
    void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
    {
        if (huart->Instance == USART2)
        {
            if (rx_byte == '\r' || rx_byte == '\n')
            {
                if (cmd_len > 0 && !cmd_pending)
                {
                    cmd_buf[cmd_len] = '\0';
                    memcpy(cmd_ready, cmd_buf, cmd_len + 1);
                    cmd_pending = true;
                }
                cmd_len = 0;
            }
            else if (cmd_len < CMD_BUF_LEN - 1)
            {
                cmd_buf[cmd_len++] = (char)rx_byte;
            }

            HAL_UART_Receive_IT(&huart2, &rx_byte, 1); /* receive next byte */
        }
    }

    /* after an error (e.g. overrun) restart receiving */
    void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
    {
        if (huart->Instance == USART2)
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