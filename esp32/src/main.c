#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/pulse_cnt.h"
#include "esp_err.h"

/* ---------- pins ---------- */
#define SERVO_GPIO 18 /* servo signal (orange/yellow wire) */
#define ENC_A_GPIO 4  /* encoder A (CLK) */
#define ENC_B_GPIO 5  /* encoder B (DT)  */

/* ---------- servo PWM: 50 Hz, pulse in microseconds ---------- */
#define SERVO_FREQ_HZ 50U
#define SERVO_PERIOD_US (1000000U / SERVO_FREQ_HZ) /* 20000 us */
#define SERVO_DUTY_RES LEDC_TIMER_14_BIT
#define SERVO_DUTY_MAX ((1U << 14) - 1U)

#define SERVO_MIN_US 500U  /* pulse for 0 deg   */
#define SERVO_MAX_US 2400U /* pulse for 180 deg */
#define SERVO_MAX_ANGLE 180U

/* ---------- encoder ---------- */
#define ENC_COUNTS_PER_DETENT 4 /* EC11: 4 counts per click (use 2 if it skips) */
#define ENC_DEG_PER_DETENT 5    /* servo degrees per click */
#define ENC_REVERSE 0           /* 1 = swap rotation direction */
#define ENC_MAX_COUNTS ((SERVO_MAX_ANGLE / ENC_DEG_PER_DETENT) * ENC_COUNTS_PER_DETENT)

static pcnt_unit_handle_t pcnt_unit;

/* ---------- servo (LEDC) ---------- */
static void servo_init(void)
{

}

/* Set servo angle 0..180 deg */
static void set_servo_angle(uint32_t angle)
{
    if (angle > SERVO_MAX_ANGLE)
    {
        angle = SERVO_MAX_ANGLE;
    }

    uint32_t pulse_us = SERVO_MIN_US +
                        ((SERVO_MAX_US - SERVO_MIN_US) * angle) / SERVO_MAX_ANGLE;
    uint32_t duty = (pulse_us * SERVO_DUTY_MAX) / SERVO_PERIOD_US;

//
}

/* ---------- encoder (PCNT hardware quadrature, counts both edges of A and B) ---------- */
static void encoder_init(void)
{

}

void app_main(void)
{
    servo_init();
    encoder_init();

    int32_t pos = ENC_MAX_COUNTS / 2; /* position in encoder counts, start at center */
    int last_cnt = 0;
    int last_angle = -1;

    while (1)
    {
        int cnt = 0;
        ESP_ERROR_CHECK(pcnt_unit_get_count(pcnt_unit, &cnt));
        int delta = cnt - last_cnt;
        last_cnt = cnt;

        /* ignore the one-off jump when the counter hits its limit and resets */
        if (delta > 16384 || delta < -16384)
        {
            delta = 0;
        }

#if ENC_REVERSE
        pos -= delta;
#else
        pos += delta;
#endif

        if (pos < 0)
        {
            pos = 0;
        }
        if (pos > ENC_MAX_COUNTS)
        {
            pos = ENC_MAX_COUNTS;
        }

        int angle = (int)((pos * ENC_DEG_PER_DETENT) / ENC_COUNTS_PER_DETENT);

        if (angle != last_angle)
        {
            last_angle = angle;
            set_servo_angle((uint32_t)angle);
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}