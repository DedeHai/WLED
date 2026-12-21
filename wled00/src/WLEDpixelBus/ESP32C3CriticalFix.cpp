/*
 * Workaround for ESP-IDF Issue #19337 (IDFGH-18585) on ESP32-C3 (present in
 * prebuilt ESP-IDF v5.5.4..v5.5.6 / v6.0.x):
 *
 * Stock rv_utils_set_intlevel_regval() writes INTERRUPT_CURRENT_CORE_INT_THRESH_REG
 * (= RVHAL_EXCM_LEVEL = 4) and immediately re-enables mstatus.MIE without a fence
 * or APB read-back. When an asynchronous priority-5 ISR (such as our high-priority
 * RMT handler) is active alongside level-1 FreeRTOS/Wi-Fi ISRs, a level-1 interrupt
 * can be taken right after csrrs while port_uxCriticalNesting[0] == 0 and THRESH == 4.
 * If that ISR yields, the next scheduled task inherits THRESH == 4 with critical
 * nesting 0, masking all level 1-3 interrupts (including the crosscore yield IRQ)
 * until the Interrupt Watchdog panics in vPortYield().
 *
 * Linked via -Wl,--wrap=vPortEnterCritical -Wl,--wrap=xPortSetInterruptMaskFromISR
 * -Wl,--wrap=vTaskSwitchContext on ESP32-C3 builds.
 */

#if defined(CONFIG_IDF_TARGET_ESP32C3) && defined(ARDUINO_ARCH_ESP32)

#include "sdkconfig.h"
#include <stdint.h>
#include "esp_attr.h"
#include "soc/soc.h"
#include "soc/interrupt_reg.h"
#include "riscv/csr.h"
#include "riscv/encoding.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"

#ifndef RVHAL_EXCM_LEVEL
#define RVHAL_EXCM_LEVEL 4
#endif
#ifndef RVHAL_INTR_ENABLE_THRESH
#define RVHAL_INTR_ENABLE_THRESH 1
#endif

extern "C" {

extern volatile UBaseType_t port_uxCriticalNesting[1];
extern volatile UBaseType_t port_uxOldInterruptState[1];
extern void __real_vTaskSwitchContext(void);

UBaseType_t IRAM_ATTR __attribute__((used)) __wrap_xPortSetInterruptMaskFromISR(void) {
    uint32_t old_mstatus = RV_CLEAR_CSR(mstatus, MSTATUS_MIE);
    uint32_t old_thresh  = REG_READ(INTERRUPT_CURRENT_CORE_INT_THRESH_REG);
    REG_WRITE(INTERRUPT_CURRENT_CORE_INT_THRESH_REG, RVHAL_EXCM_LEVEL);
    asm volatile("fence" ::: "memory");
    (void)REG_READ(INTERRUPT_CURRENT_CORE_INT_THRESH_REG);
    asm volatile("" ::: "memory");
    RV_SET_CSR(mstatus, old_mstatus & MSTATUS_MIE);
    return (UBaseType_t)old_thresh;
}

void IRAM_ATTR __attribute__((used)) __wrap_vPortEnterCritical(void) {
    uint32_t old_mstatus = RV_CLEAR_CSR(mstatus, MSTATUS_MIE);
    uint32_t old_thresh  = REG_READ(INTERRUPT_CURRENT_CORE_INT_THRESH_REG);
    REG_WRITE(INTERRUPT_CURRENT_CORE_INT_THRESH_REG, RVHAL_EXCM_LEVEL);
    asm volatile("fence" ::: "memory");
    (void)REG_READ(INTERRUPT_CURRENT_CORE_INT_THRESH_REG);
    UBaseType_t nesting = port_uxCriticalNesting[0] + 1;
    port_uxCriticalNesting[0] = nesting;
    if (nesting == 1) {
        port_uxOldInterruptState[0] = (UBaseType_t)old_thresh;
    }
    asm volatile("" ::: "memory");
    RV_SET_CSR(mstatus, old_mstatus & MSTATUS_MIE);
}

void IRAM_ATTR __attribute__((used)) __wrap_vTaskSwitchContext(void) {
    /*
     * Safety net for any prebuilt IDF routine that inlined rv_utils_set_intlevel_regval()
     * directly without going through vPortEnterCritical() or xPortSetInterruptMaskFromISR().
     * Called from rtos_int_exit with MIE == 0 and port_uxInterruptNesting[0] == 0.
     */
    if (port_uxCriticalNesting[0] == 0 &&
        REG_READ(INTERRUPT_CURRENT_CORE_INT_THRESH_REG) > RVHAL_INTR_ENABLE_THRESH) {
        REG_WRITE(INTERRUPT_CURRENT_CORE_INT_THRESH_REG, RVHAL_INTR_ENABLE_THRESH);
        asm volatile("fence" ::: "memory");
    }
    __real_vTaskSwitchContext();
}

} /* extern "C" */

#endif /* CONFIG_IDF_TARGET_ESP32C3 && ARDUINO_ARCH_ESP32 */
