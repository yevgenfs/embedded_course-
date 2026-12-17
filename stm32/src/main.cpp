#include "stm32f4xx_hal.h"

#define LED_PIN     14U   /* PC14, active high (external green LED) */
#define BTN_PIN     0U    /* PB0, pressed = high */
#define BLINK_MS    200U

#ifdef __cplusplus
extern "C"
{
#endif
    /* HAL tick: required for HAL_Delay() */
    void SysTick_Handler(void)
    {
        HAL_IncTick();
    }
#ifdef __cplusplus
}
#endif

int main(void)
{
    HAL_Init();   /* SysTick 1 ms, default 16 MHz HSI */

}