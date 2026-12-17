#include "stm32f4xx_hal.h"

#define LED_PIN 14U /* PC14, active high (external green LED) */
#define BTN_PIN 0U  /* PB0, pressed = high */
#define BLINK_MS 200U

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
    HAL_Init(); /* SysTick 1 ms, default 16 MHz HSI */

    RCC->AHB1ENR |= RCC_AHB1ENR_GPIOBEN | RCC_AHB1ENR_GPIOCEN;

    GPIOC->MODER &= ~(3 << (LED_PIN * 2)); // 00
    GPIOC->MODER |= (1 << (LED_PIN * 2));  // 01
    GPIOC->ODR &= ~(1 << (LED_PIN));   // 0

    GPIOB->MODER &= ~(3 << (BTN_PIN * 2)); // 00
    GPIOB->PUPDR &= ~(3 << (BTN_PIN * 2));
    GPIOB->PUPDR |= (2 << (BTN_PIN * 2));

    while (1)
    {
        if (GPIOB->IDR & (1 << BTN_PIN))
        {
            GPIOC->ODR ^= (1 << (LED_PIN)); 
            HAL_Delay(BLINK_MS);
        }
        else{
            GPIOC->ODR &= ~(1 << (LED_PIN)); 
        }
    }
}