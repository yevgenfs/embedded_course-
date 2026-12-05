/*
 * STM32F411 (Black Pill) + HAL
 * Годинник з термометром на OLED: час і дата з RTC DS3231, температура
 * з BMP280, усе по I2C через переривання.
 *
 * Як це працює (коротко):
 *   1. Раз на секунду SysTick ставить прапорець update_due.
 *   2. main() прокидається, читає час (RTC) і температуру (BMP280) по I2C
 *      і малює їх на OLED (теж I2C).
 *   3. Кожна передача по I2C запускається функцією HAL_I2C_..._IT і
 *      виконується в перериваннях. Поки вона йде, процесор спить у __WFI().
 *   4. По UART (115200 8N1) приймаються команди:
 *        set-time DD:MM:YYYY HH:MM:SS   встановити час RTC
 *        get-log                        вивести рядок журналу (останні дані)
 *      Журнал у UART автоматично НЕ виводиться, а лише за командою get-log.
 *
 * Пристрої на шині I2C1:
 *   0x3C  OLED SSD1306 128x64 (тільки запис)
 *   0x68  RTC DS3231 (регістри часу, читання і запис)
 *   0x76  BMP280 (використовується тільки температура)
 *   0x50  EEPROM на модулі RTC (у програмі не використовується)
 *
 * Піни:
 *   USART2: PA2 = TX, PA3 = RX (AF7)
 *   I2C1:   PB6 = SCL, PB7 = SDA (AF4)
 */

#include "stm32f4xx_hal.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* ====================== налаштування ====================== */

#define I2C_SPEED_HZ 400000U /* 400 кГц: швидкий режим (Fast-mode) */
#define I2C_TIMEOUT_MS 50U   /* якщо передача триває довше, шина вважається завислою */

/* 7-бітні адреси. HAL чекає адресу, зсунуту на 1 біт вліво (там біт R/W),
   тому в функціях нижче скрізь (addr << 1). */
#define OLED_ADDR 0x3C
#define RTC_ADDR 0x68
#define BMP_ADDR 0x76 /* 0x77, якщо вивід SDO датчика підключено до VCC */

#define OLED_COL_OFFSET 0 /* початкова колонка: 0 для SSD1306, 2 для SH1106 */

#define UPDATE_PERIOD_MS 1000U /* як часто оновлювати екран */
#define CMD_BUF_LEN 48         /* максимальна довжина команди з UART */

/* ====================== глобальні змінні ====================== */

UART_HandleTypeDef huart2;
I2C_HandleTypeDef hi2c1;

/* --- прийом по UART (заповнюється в перериванні) --- */
static uint8_t rx_byte;                   /* один прийнятий байт */
static char cmd_buf[CMD_BUF_LEN];         /* рядок, що зараз набирається */
static uint8_t cmd_len = 0;               /* скільки символів уже набрано */
static char cmd_ready[CMD_BUF_LEN];       /* готовий рядок, його розбирає main() */
static volatile bool cmd_pending = false; /* true = у cmd_ready чекає команда */

/* --- передача по UART (printf відправляє дані в перериванні) --- */
static uint8_t tx_buf[64];

/* --- стан поточної передачі I2C (змінюється в перериваннях) --- */
enum
{
    I2C_BUSY, /* передача триває */
    I2C_OK,   /* завершилась успішно (є ACK) */
    I2C_FAIL  /* NACK або помилка шини */
};
static volatile uint8_t i2c_state = I2C_OK;

/* Ставиться в SysTick_Handler раз на UPDATE_PERIOD_MS, скидається в main() */
static volatile bool update_due = false;

/* ====================== ініціалізація периферії ====================== */

static void GPIO_Init(void)
{
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();

    GPIO_InitTypeDef g = {0};

    /* USART2: PA2 = TX, PA3 = RX, альтернативна функція AF7 */
    g.Pin = GPIO_PIN_2 | GPIO_PIN_3;
    g.Mode = GPIO_MODE_AF_PP;
    g.Pull = GPIO_PULLUP;
    g.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    g.Alternate = GPIO_AF7_USART2;
    HAL_GPIO_Init(GPIOA, &g);

    /* I2C1: PB6 = SCL, PB7 = SDA, альтернативна функція AF4.
       Режим open-drain (AF_OD) обов'язковий для I2C: лінію можна тільки
       притиснути до землі, а високий рівень дають підтягувальні резистори.
       Модулі RTC, OLED і BMP280 мають власні резистори, внутрішніх тут мало. */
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

    /* Запускаємо прийом одного байта. Після кожного прийнятого байта
       HAL викликає HAL_UART_RxCpltCallback, а там прийом запускається знову. */
    HAL_UART_Receive_IT(&huart2, &rx_byte, 1);
}

static void I2C1_Init(void)
{
    __HAL_RCC_I2C1_CLK_ENABLE();

    hi2c1.Instance = I2C1;
    hi2c1.Init.ClockSpeed = I2C_SPEED_HZ;
    hi2c1.Init.DutyCycle = I2C_DUTYCYCLE_2; /* співвідношення low/high тактів SCL у Fast-mode */
    hi2c1.Init.OwnAddress1 = 0;             /* ми тільки master, власна адреса не потрібна */
    hi2c1.Init.OwnAddress2 = 0;
    hi2c1.Init.AddressingMode = I2C_ADDRESSINGMODE_7BIT;
    hi2c1.Init.DualAddressMode = I2C_DUALADDRESS_DISABLE;
    hi2c1.Init.GeneralCallMode = I2C_GENERALCALL_DISABLE;
    hi2c1.Init.NoStretchMode = I2C_NOSTRETCH_DISABLE;
    HAL_I2C_Init(&hi2c1);

    /* Два вектори переривань I2C:
       EV (events) = подія передачі: START відправлено, адресу відправлено, байт готовий...
       ER (errors) = помилка: NACK, втрата арбітражу, помилка шини. */
    HAL_NVIC_SetPriority(I2C1_EV_IRQn, 2, 0);
    HAL_NVIC_EnableIRQ(I2C1_EV_IRQn);
    HAL_NVIC_SetPriority(I2C1_ER_IRQn, 2, 0);
    HAL_NVIC_EnableIRQ(I2C1_ER_IRQn);
}

/* ====================== допоміжні функції I2C ======================
 *
 * Усі функції нижче працюють однаково:
 *   1. ставлять i2c_state = I2C_BUSY (ДО запуску, бо переривання може
 *      спрацювати одразу);
 *   2. запускають передачу функцією HAL_I2C_..._IT, яка повертається одразу;
 *   3. викликають i2c_wait(), що чекає завершення передачі.
 * Саму передачу виконують I2C1_EV_IRQHandler і I2C1_ER_IRQHandler.
 */

/* Перезапуск периферії I2C (якщо шина зависла) */
static void i2c_reset(void)
{
    HAL_I2C_DeInit(&hi2c1);
    HAL_I2C_Init(&hi2c1);
    i2c_state = I2C_OK;
}

/* Чекає, поки callback виставить I2C_OK або I2C_FAIL.
   Поки чекаємо, процесор спить у __WFI() і прокидається від будь-якого
   переривання (SysTick будить щонайменше раз на 1 мс).
   Повертає true, якщо передача пройшла без помилок. */
static bool i2c_wait(void)
{
    uint32_t start = HAL_GetTick();

    while (i2c_state == I2C_BUSY)
    {
        if ((HAL_GetTick() - start) > I2C_TIMEOUT_MS)
        {
            i2c_reset(); /* шина зависла, наприклад SDA тримає пристрій */
            return false;
        }
        __WFI();
    }
    return (i2c_state == I2C_OK);
}

/* Простий запис: надсилає buf як є.
   На шині: S | addr+W | ACK | buf[0] | ACK | ... | buf[len-1] | ACK | P
   Використовується для OLED (перший байт буфера це керувальний байт). */
static bool i2c_write(uint8_t addr, uint8_t *buf, uint16_t len)
{
    i2c_state = I2C_BUSY;
    if (HAL_I2C_Master_Transmit_IT(&hi2c1, (uint16_t)(addr << 1), buf, len) != HAL_OK)
    {
        i2c_reset();
        return false;
    }
    return i2c_wait();
}

/* Читання регістрів: спочатку записуємо номер регістра (так пристрій
   встановлює внутрішній вказівник), потім повторним START перемикаємось
   на читання.
   На шині: S | addr+W | ACK | reg | ACK | Sr | addr+R | ACK | data0 | ACK ... dataN | NACK | P
   Останній байт master підтверджує NACK, цим він каже "досить". */
static bool i2c_reg_read(uint8_t addr, uint8_t reg, uint8_t *buf, uint16_t len)
{
    i2c_state = I2C_BUSY;
    if (HAL_I2C_Mem_Read_IT(&hi2c1, (uint16_t)(addr << 1), reg,
                            I2C_MEMADD_SIZE_8BIT, buf, len) != HAL_OK)
    {
        i2c_reset();
        return false;
    }
    return i2c_wait();
}

/* Запис у регістри: номер регістра, потім байти даних.
   На шині: S | addr+W | ACK | reg | ACK | data0 | ACK | ... | P
   Вказівник регістра після кожного байта збільшується сам. */
static bool i2c_reg_write(uint8_t addr, uint8_t reg, uint8_t *buf, uint16_t len)
{
    i2c_state = I2C_BUSY;
    if (HAL_I2C_Mem_Write_IT(&hi2c1, (uint16_t)(addr << 1), reg,
                             I2C_MEMADD_SIZE_8BIT, buf, len) != HAL_OK)
    {
        i2c_reset();
        return false;
    }
    return i2c_wait();
}

/* ====================== RTC (DS3231) ======================
 *
 * Регістри часу (значення у форматі BCD, тобто кожна десяткова цифра
 * займає 4 біти: 59 секунд = 0x59):
 *   0x00 секунди   0x01 хвилини   0x02 години   0x03 не використовується
 *   0x04 число     0x05 місяць    0x06 рік (00..99)
 *   0x0F статус (біт 7 = OSF, "осцилятор зупинявся, час недостовірний")
 */

typedef struct
{
    int year; /* 2000..2099 */
    int month;
    int day;
    int hour;
    int min;
    int sec;
} rtc_time_t;

/* BCD -> число: старша цифра * 10 + молодша. Приклад: 0x59 -> 59 */
static uint8_t bcd2bin(uint8_t v)
{
    return (uint8_t)((v >> 4) * 10U + (v & 0x0FU));
}

/* число -> BCD. Приклад: 59 -> 0x59 */
static uint8_t bin2bcd(int v)
{
    return (uint8_t)(((v / 10) << 4) | (v % 10));
}

/* Читає час одним запитом: 7 байтів з регістрів 0x00..0x06.
   Усі значення беруться з одного моменту, тому не буває, що секунди
   перескочили між читанням хвилин і годин. */
static bool rtc_read(rtc_time_t *t)
{
    uint8_t r[7];

    if (!i2c_reg_read(RTC_ADDR, 0x00, r, sizeof(r)))
    {
        return false;
    }

    /* Маски прибирають службові біти регістрів, лишаючи лише цифри. */
    t->sec = bcd2bin(r[0] & 0x7F);
    t->min = bcd2bin(r[1] & 0x7F);
    t->hour = bcd2bin(r[2] & 0x3F); /* 24-годинний режим (біт 6 = 0) */
    /* r[3] не використовується */
    t->day = bcd2bin(r[4] & 0x3F);
    t->month = bcd2bin(r[5] & 0x1F); /* біт 7 це біт століття, його ігноруємо */
    t->year = 2000 + bcd2bin(r[6]);
    return true;
}

/* Записує час: одним запитом 7 байтів у регістри 0x00..0x06,
   потім очищає прапорець OSF у регістрі статусу 0x0F. */
static bool rtc_set(const rtc_time_t *t)
{
    uint8_t r[7];

    r[0] = bin2bcd(t->sec);
    r[1] = bin2bcd(t->min);
    r[2] = bin2bcd(t->hour); /* біт 6 = 0, тобто 24-годинний режим */
    r[3] = 1;                /* регістр не використовується, але має містити значення 1..7 */
    r[4] = bin2bcd(t->day);
    r[5] = bin2bcd(t->month);
    r[6] = bin2bcd(t->year - 2000);

    if (!i2c_reg_write(RTC_ADDR, 0x00, r, sizeof(r)))
    {
        return false;
    }

    /* Очищаємо прапорець "осцилятор зупинявся" (OSF) у регістрі статусу. */
    uint8_t status = 0x00;
    return i2c_reg_write(RTC_ADDR, 0x0F, &status, 1);
}

/* ====================== BMP280 (датчик температури) ======================
 *
 * Модуль GY-BMP280, адреса 0x76 (вивід SDO на землі).
 * Датчик віддає лише "сире" 20-бітне число, а температуру в °C треба
 * порахувати за формулою виробника з калібрувальних коефіцієнтів
 * dig_T1..dig_T3. Їх записано на заводі в самому датчику, тому їх читаємо
 * один раз при старті.
 *
 * Регістри, які використовує програма:
 *   0xD0        ID чипа: 0x58 = BMP280, 0x60 = BME280
 *   0xE0        reset: запис 0xB6 = програмне скидання
 *   0x88..0x8D  калібрувальні коефіцієнти T1, T2, T3 (по 2 байти, молодший першим)
 *   0xF4        ctrl_meas: що і як вимірювати (біти 7..5 температура,
 *               біти 4..2 тиск, біти 1..0 режим)
 *   0xF5        config: пауза між вимірюваннями у normal-режимі
 *   0xFA..0xFC  сирий результат температури (20 біт)
 * Тиск у цій програмі не вимірюється (oversampling тиску = skipped).
 */

static uint16_t dig_T1;
static int16_t dig_T2, dig_T3;

/* Збирає 16-бітне число з двох байтів, де b[i] молодший, b[i+1] старший */
#define LE16(b, i) ((uint16_t)((b)[(i) + 1] << 8 | (b)[(i)]))

static bool bmp280_init(void)
{
    uint8_t id = 0;
    uint8_t c[6];

    /* 1. Перевірка ID: переконуємось, що за адресою 0x76 справді BMP280/BME280 */
    if (!i2c_reg_read(BMP_ADDR, 0xD0, &id, 1))
    {
        return false;
    }
    printf("BMP chip id = 0x%02X\r\n", id);
    if (id != 0x58 && id != 0x60)
    {
        return false;
    }

    /* 2. Програмне скидання й пауза, щоб датчик встиг перезапуститись */
    uint8_t v = 0xB6;
    i2c_reg_write(BMP_ADDR, 0xE0, &v, 1);
    HAL_Delay(10);

    /* 3. Калібрувальні коефіцієнти температури: 6 байтів з 0x88 */
    if (!i2c_reg_read(BMP_ADDR, 0x88, c, sizeof(c)))
    {
        return false;
    }
    dig_T1 = LE16(c, 0);
    dig_T2 = (int16_t)LE16(c, 2);
    dig_T3 = (int16_t)LE16(c, 4);

    /* 4. Налаштування. Спочатку config, потім ctrl_meas: запис у config
          у normal-режимі може ігноруватись, а ctrl_meas запускає вимірювання. */
    v = 0xA0; /* config: пауза між вимірюваннями 1000 мс, фільтр вимкнено */
    if (!i2c_reg_write(BMP_ADDR, 0xF5, &v, 1))
    {
        return false;
    }
    v = 0x43; /* ctrl_meas: температура x2 (010), тиск пропустити (000), normal-режим (11) */
    return i2c_reg_write(BMP_ADDR, 0xF4, &v, 1);
}

/* Формула компенсації з даташита BMP280 (32-бітна цілочисельна).
   Вхід: сире значення adc_T. Вихід: температура в сотих долях °C
   (2345 означає 23.45 °C). */
static int32_t bmp280_comp_T(int32_t adc_T)
{
    int32_t var1 = ((((adc_T >> 3) - ((int32_t)dig_T1 << 1))) * ((int32_t)dig_T2)) >> 11;
    int32_t var2 = (((((adc_T >> 4) - ((int32_t)dig_T1)) *
                      ((adc_T >> 4) - ((int32_t)dig_T1))) >>
                     12) *
                    ((int32_t)dig_T3)) >>
                   14;
    int32_t t_fine = var1 + var2;
    return (t_fine * 5 + 128) >> 8;
}

/* Читає температуру: 3 байти з 0xFA, збирає 20-бітне число і рахує °C.
   Повертає false, якщо зв'язку немає або вимірювання ще не готове. */
static bool bmp280_read_temp(int32_t *temp_c100)
{
    uint8_t d[3];

    if (!i2c_reg_read(BMP_ADDR, 0xFA, d, sizeof(d)))
    {
        return false;
    }

    /* 20 біт: d[0] = біти 19..12, d[1] = біти 11..4, d[2] старші 4 біти = біти 3..0 */
    int32_t adc_T = ((int32_t)d[0] << 12) | ((int32_t)d[1] << 4) | (d[2] >> 4);

    if (adc_T == 0x80000) /* значення після скидання: вимірювання ще не було */
    {
        return false;
    }

    *temp_c100 = bmp280_comp_T(adc_T);
    return true;
}

/* ====================== OLED (SSD1306) ======================
 *
 * Кожна передача на OLED починається з керувального байта:
 *   0x00 -> далі йдуть КОМАНДИ
 *   0x40 -> далі йдуть ДАНІ для екрана
 *
 * Пам'ять екрана 128x64 поділена на 8 сторінок по 8 рядків пікселів.
 * Один байт даних це 8 пікселів одного СТОВПЧИКА сторінки,
 * молодший біт (біт 0) це верхній піксель.
 * Тому шрифт нижче теж зберігається стовпчиками й копіюється без перетворень.
 */

/* Шрифт 5x7: кожен символ це 5 стовпчиків. Біт 0 це верхній піксель.
   Тут лише символи, які виводить програма (цифри, пробіл, '-', ':', '.', 'T', 'C').
   Щоб додати символ, додайте рядок {'x', {c0, c1, c2, c3, c4}}. */
static const struct
{
    char c;
    uint8_t col[5];
} font[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00}},
    {'-', {0x08, 0x08, 0x08, 0x08, 0x08}},
    {'.', {0x00, 0x60, 0x60, 0x00, 0x00}},
    {':', {0x00, 0x36, 0x36, 0x00, 0x00}},
    {'0', {0x3E, 0x51, 0x49, 0x45, 0x3E}},
    {'1', {0x00, 0x42, 0x7F, 0x40, 0x00}},
    {'2', {0x42, 0x61, 0x51, 0x49, 0x46}},
    {'3', {0x21, 0x41, 0x45, 0x4B, 0x31}},
    {'4', {0x18, 0x14, 0x12, 0x7F, 0x10}},
    {'5', {0x27, 0x45, 0x45, 0x45, 0x39}},
    {'6', {0x3C, 0x4A, 0x49, 0x49, 0x30}},
    {'7', {0x01, 0x71, 0x09, 0x05, 0x03}},
    {'8', {0x36, 0x49, 0x49, 0x49, 0x36}},
    {'9', {0x06, 0x49, 0x49, 0x29, 0x1E}},
    {'C', {0x3E, 0x41, 0x41, 0x41, 0x22}},
    {'T', {0x01, 0x01, 0x7F, 0x01, 0x01}},
};

static uint8_t oled_cbuf[40];      /* [0] = 0x00 (команди), далі самі команди */
static uint8_t oled_dbuf[1 + 128]; /* [0] = 0x40 (дані), далі одна сторінка 128 байтів */

/* Надсилає одну або кілька команд.
   На шині: S | 0x78 | ACK | 0x00 | cmd0 | cmd1 | ... | P  (0x78 = 0x3C << 1) */
static bool oled_cmd(const uint8_t *cmd, uint8_t len)
{
    oled_cbuf[0] = 0x00; /* керувальний байт: далі команди */
    memcpy(&oled_cbuf[1], cmd, len);
    return i2c_write(OLED_ADDR, oled_cbuf, (uint16_t)(len + 1));
}

/* Вибирає сторінку (0..7) і ставить колонку на початок.
   0xB0|page = номер сторінки, 0x00|low і 0x10|high = молодша і старша
   частини номера колонки. */
static bool oled_set_page(uint8_t page)
{
    uint8_t c[3] = {
        (uint8_t)(0xB0 | page),
        (uint8_t)(0x00 | (OLED_COL_OFFSET & 0x0F)),
        (uint8_t)(0x10 | (OLED_COL_OFFSET >> 4))};
    return oled_cmd(c, sizeof(c));
}

/* Очищає весь екран: записує нулі в усі 8 сторінок. */
static bool oled_clear(void)
{
    oled_dbuf[0] = 0x40; /* керувальний байт: далі дані */
    memset(&oled_dbuf[1], 0, 128);
 
    for (uint8_t page = 0; page < 8; page++)
    {
        if (!oled_set_page(page) || !i2c_write(OLED_ADDR, oled_dbuf, sizeof(oled_dbuf)))
        {
            return false;
        }
    }
    return true;
}

/* Налаштовує контролер SSD1306 однією послідовністю команд і вмикає екран. */
static bool oled_init(void)
{
    static const uint8_t init[] = {
        0xAE,       /* вимкнути дисплей на час налаштування */
        0xD5, 0x80, /* частота внутрішнього генератора (за замовчуванням) */
        0xA8, 0x3F, /* кількість рядків: 64 */
        0xD3, 0x00, /* вертикальний зсув зображення: немає */
        0x40,       /* перший рядок пам'яті відображається зверху */
        0x8D, 0x14, /* увімкнути внутрішній перетворювач напруги для OLED (без нього екран темний) */
        0x20, 0x02, /* режим адресації: по сторінках */
        0xA1,       /* віддзеркалити колонки (щоб текст не був дзеркальним) */
        0xC8,       /* перевернути порядок рядків (разом з 0xA1 це поворот на 180°) */
        0xDA, 0x12, /* схема підключення рядків для 128x64 */
        0x81, 0xCF, /* яскравість */
        0xD9, 0xF1, /* тривалість попереднього заряду пікселів */
        0xDB, 0x40, /* рівень напруги VCOMH */
        0xA4,       /* показувати вміст пам'яті (0xA5 засвітило б усі пікселі) */
        0xA6,       /* нормальні кольори (0xA7 інвертує) */
        0xAF        /* увімкнути дисплей */
    };

    if (!oled_cmd(init, sizeof(init)))
    {
        return false;
    }
    return oled_clear();
}

/* Виводить рядок тексту в рядок екрана line = 0..3.
   Рядки тексту лежать на парних сторінках 0, 2, 4, 6, а непарні
   лишаються порожніми як відступ між рядками.
   Кожен символ займає 6 пікселів: 5 стовпчиків шрифту й 1 порожній.
   У рядок вміщується 21 символ (128 / 6). */
static bool oled_print_line(uint8_t line, const char *s)
{
    oled_dbuf[0] = 0x40;           /* керувальний байт: далі дані */
    memset(&oled_dbuf[1], 0, 128); /* спочатку чорна сторінка, старий текст стирається */

    uint8_t x = 0; /* поточна колонка */
    for (; *s && (x + 6) <= 128; s++, x += 6)
    {
        /* шукаємо символ у таблиці шрифту; якщо його там немає, лишається порожнє місце */
        for (uint32_t i = 0; i < sizeof(font) / sizeof(font[0]); i++)
        {
            if (font[i].c == *s)
            {
                memcpy(&oled_dbuf[1 + x], font[i].col, 5);
                break;
            }
        }
    }

    /* вибираємо сторінку й відправляємо 128 байтів даних */
    return oled_set_page((uint8_t)(line * 2)) &&
           i2c_write(OLED_ADDR, oled_dbuf, sizeof(oled_dbuf));
}

/* ====================== програма ====================== */

/* Останній вимір. З нього команда get-log бере дані для журналу.
   Змінюється й читається тільки з main(), тому volatile не потрібен. */
static struct
{
    bool valid;        /* true після першого оновлення */
    bool rtc_ok;       /* час прочитано без помилки */
    rtc_time_t time;
    bool temp_ok;      /* температуру прочитано без помилки */
    int32_t temp_c100; /* температура в сотих долях °C: 2345 = 23.45 °C */
} last;

/* Перетворює температуру з сотих долей °C у текст: 2345 -> "23.45", -530 -> "-5.30" */
static void format_temp(char *out, size_t n, int32_t c100)
{
    int32_t a = (c100 < 0) ? -c100 : c100; /* модуль числа */
    snprintf(out, n, "%s%ld.%02ld", (c100 < 0) ? "-" : "", (long)(a / 100), (long)(a % 100));
}

/* Раз на секунду: читає RTC і датчик температури, малює час (рядок 0),
   дату (рядок 1) і температуру (рядок 2). Якщо пристрій не відповів,
   показує прочерки. У UART тут нічого не виводиться: журнал надсилається
   лише за командою get-log. */
static void update_display(void)
{
    rtc_time_t t;
    int32_t temp = 0;
    char line[24];
    char tbuf[12];

    bool rtc_ok = rtc_read(&t);
    bool temp_ok = bmp280_read_temp(&temp);

    /* запам'ятовуємо результат для get-log */
    last.valid = true;
    last.rtc_ok = rtc_ok;
    if (rtc_ok)
    {
        last.time = t;
    }
    last.temp_ok = temp_ok;
    last.temp_c100 = temp;

    /* рядок 0: час */
    if (rtc_ok)
    {
        snprintf(line, sizeof(line), "%02d:%02d:%02d", t.hour, t.min, t.sec);
    }
    else
    {
        strcpy(line, "--:--:--");
    }
    oled_print_line(0, line);

    /* рядок 1: дата у форматі дд:мм:рррр */
    if (rtc_ok)
    {
        snprintf(line, sizeof(line), "%02d:%02d:%04d", t.day, t.month, t.year);
    }
    else
    {
        strcpy(line, "--:--:----");
    }
    oled_print_line(1, line);

    /* рядок 2: температура */
    if (temp_ok)
    {
        format_temp(tbuf, sizeof(tbuf), temp);
        snprintf(line, sizeof(line), "T: %s C", tbuf);
    }
    else
    {
        strcpy(line, "T: --.-- C");
    }
    oled_print_line(2, line);
}

/* Команда get-log: надсилає в UART один рядок журналу з останніх даних,
   які вже показані на екрані. Приклад: "03:12:2026 14:30:00  T=23.45 C" (дд:мм:рррр гг:хх:сс) */
static void print_log(void)
{
    if (!last.valid)
    {
        printf("No data yet\r\n"); /* ще не минула перша секунда */
        return;
    }

    if (last.rtc_ok)
    {
        printf("%02d:%02d:%04d %02d:%02d:%02d",
               last.time.day, last.time.month, last.time.year,
               last.time.hour, last.time.min, last.time.sec);
    }
    else
    {
        printf("RTC error");
    }

    if (last.temp_ok)
    {
        char tbuf[12];
        format_temp(tbuf, sizeof(tbuf), last.temp_c100);
        printf("  T=%s C\r\n", tbuf);
    }
    else
    {
        printf("  T=error\r\n");
    }
}

/* Розбирає команду з UART. Команди:
   set-time DD:MM:YYYY HH:MM:SS   (наприклад: set-time 03:12:2026 14:30:00)
   get-log                        (вивести рядок журналу) */
static void handle_command(const char *cmd)
{
    if (strncmp(cmd, "set-time ", 9) == 0)
    {
        rtc_time_t t;
        /* sscanf має розібрати рівно 6 чисел, потім перевіряємо діапазони */
        if (sscanf(cmd + 9, "%d:%d:%d %d:%d:%d", &t.day, &t.month, &t.year,
                   &t.hour, &t.min, &t.sec) == 6 &&
            t.year >= 2000 && t.year <= 2099 && t.month >= 1 && t.month <= 12 &&
            t.day >= 1 && t.day <= 31 && t.hour >= 0 && t.hour <= 23 &&
            t.min >= 0 && t.min <= 59 && t.sec >= 0 && t.sec <= 59)
        {
            printf(rtc_set(&t) ? "Time set\r\n" : "RTC write failed\r\n");
        }
        else
        {
            printf("Bad format, use: set-time 03:12:2026 14:30:00\r\n");
        }
    }
    else if (strcmp(cmd, "get-log") == 0)
    {
        print_log();
    }
    else
    {
        printf("Unknown command: %s\r\nUse: set-time DD:MM:YYYY HH:MM:SS | get-log\r\n", cmd);
    }
}

void Error_Handler(void);

int main(void)
{
    HAL_Init();
    GPIO_Init();
    UART2_Init();
    I2C1_Init();

    setvbuf(stdout, NULL, _IONBF, 0); /* printf без буфера: текст іде одразу */

    printf("OLED + RTC + BMP280 demo\r\n");
    printf("Commands: set-time DD:MM:YYYY HH:MM:SS | get-log\r\n");

    if (!oled_init())
    {
        printf("OLED init failed\r\n");
    }
    if (!bmp280_init())
    {
        printf("BMP280 init failed\r\n");
    }

    while (1)
    {
        /* прийшла команда з UART */
        if (cmd_pending)
        {
            handle_command(cmd_ready);
            cmd_pending = false;
        }

        /* пройшла секунда: оновити екран */
        if (update_due)
        {
            update_due = false;
            update_display();
        }

        /* спимо до наступного переривання (SysTick будить щонайменше раз на 1 мс) */
        __WFI();
    }
}

/* ====================== обробники переривань і callback-и ====================== */

#ifdef __cplusplus
extern "C"
{
#endif
    /* Викликається кожну 1 мс. HAL_IncTick() збільшує лічильник для HAL_GetTick().
       Раз на UPDATE_PERIOD_MS ставимо прапорець оновлення екрана. */
    void SysTick_Handler(void)
    {
        static uint32_t ms = 0;

        HAL_IncTick();
        if (++ms >= UPDATE_PERIOD_MS)
        {
            ms = 0;
            update_due = true;
        }
    }

    void USART2_IRQHandler(void)
    {
        HAL_UART_IRQHandler(&huart2);
    }

    /* Події I2C (START, адреса, байт готовий...) обробляє HAL */
    void I2C1_EV_IRQHandler(void)
    {
        HAL_I2C_EV_IRQHandler(&hi2c1);
    }

    /* Помилки I2C (NACK, помилка шини...) обробляє HAL */
    void I2C1_ER_IRQHandler(void)
    {
        HAL_I2C_ER_IRQHandler(&hi2c1);
    }

    /* --- callback-и завершення передачі I2C: повідомляють i2c_wait() --- */

    /* завершився простий запис (i2c_write, тобто OLED) */
    void HAL_I2C_MasterTxCpltCallback(I2C_HandleTypeDef *hi2c)
    {
        if (hi2c->Instance == I2C1)
        {
            i2c_state = I2C_OK;
        }
    }

    /* завершився запис у регістри (i2c_reg_write) */
    void HAL_I2C_MemTxCpltCallback(I2C_HandleTypeDef *hi2c)
    {
        if (hi2c->Instance == I2C1)
        {
            i2c_state = I2C_OK;
        }
    }

    /* завершилось читання регістрів (i2c_reg_read) */
    void HAL_I2C_MemRxCpltCallback(I2C_HandleTypeDef *hi2c)
    {
        if (hi2c->Instance == I2C1)
        {
            i2c_state = I2C_OK;
        }
    }

    /* пристрій не відповів (NACK) або сталася помилка шини */
    void HAL_I2C_ErrorCallback(I2C_HandleTypeDef *hi2c)
    {
        if (hi2c->Instance == I2C1)
        {
            i2c_state = I2C_FAIL;
        }
    }

    /* Прийнято один байт з UART. Збираємо рядок до Enter (CR або LF),
       готовий рядок копіюємо в cmd_ready для main(). */
    void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
    {
        if (huart->Instance == USART2)
        {
            if (rx_byte == '\r' || rx_byte == '\n')
            {
                /* кінець рядка: передаємо команду в main(), якщо попередня вже оброблена */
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
                cmd_buf[cmd_len++] = (char)rx_byte; /* додаємо символ до рядка */
            }

            HAL_UART_Receive_IT(&huart2, &rx_byte, 1); /* чекаємо наступний байт */
        }
    }

    /* Після помилки UART (наприклад, переповнення) прийом треба запустити заново */
    void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
    {
        if (huart->Instance == USART2)
        {
            HAL_UART_Receive_IT(&huart2, &rx_byte, 1);
        }
    }

    /* Підключає printf до UART. Дані копіюються в tx_buf і відправляються
       в перериванні; функція чекає, лише якщо попередня передача ще йде. */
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

            /* чекаємо, поки UART вільний */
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

/* Виклик при невиправній помилці: вимикає переривання і зупиняється */
void Error_Handler(void)
{
    __disable_irq();
    while (1)
    {
    }
}
