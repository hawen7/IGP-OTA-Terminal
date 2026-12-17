/**
  * @file    app_led.c
  * @brief   LED1(PF8) ×´Ì¬¿ØÖÆ
  */
#include "app_led.h"

void app_led_set(uint8_t on)
{
	HAL_GPIO_WritePin(LED1_GPIO_Port, LED1_Pin, on ? GPIO_PIN_RESET : GPIO_PIN_SET);
}

uint8_t app_led_get(void)
{
	return (HAL_GPIO_ReadPin(LED1_GPIO_Port, LED1_Pin) == GPIO_PIN_RESET) ? 1 : 0;
}

void app_led_toggle(void)
{
	HAL_GPIO_TogglePin(LED1_GPIO_Port, LED1_Pin);
}
