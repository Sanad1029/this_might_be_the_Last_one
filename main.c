
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <math.h>
#include "tm4c123gh6pm.h"
#include "arm_math.h"

#define SAMPLE_COUNT    1024
#define SAMPLING_FREQ   10240.0f    /* 10.24 kHz */
#define FUND_FREQ       50.0f
#define SYSCLK          16000000UL

#define KNOWN_SEC_PEAK  17.0f       /* 12 Vrms -> 12*sqrt(2) ≈ 16.97 Vpeak */

volatile uint16_t adcBuffer[SAMPLE_COUNT];
volatile int sampleIndex = 0;
volatile int samplingDone = 0;

float32_t input_adc_volts[SAMPLE_COUNT];
float32_t input_grid_volts[SAMPLE_COUNT];
float32_t fft_output[SAMPLE_COUNT];
float32_t magnitude[SAMPLE_COUNT/2];

/* ---------- UART0 (PA0/PA1) ---------- */
void UART0_Init(void)
{
    SYSCTL_RCGCUART_R |= 1;
    SYSCTL_RCGCGPIO_R |= 1;
    while ((SYSCTL_PRGPIO_R & 1) == 0) {}

    UART0_CTL_R &= ~1;
    UART0_IBRD_R = 8;
    UART0_FBRD_R = 44;
    UART0_LCRH_R = 0x70;
    UART0_CTL_R = 0x301;

    GPIO_PORTA_AFSEL_R |= 0x03;
    GPIO_PORTA_PCTL_R = (GPIO_PORTA_PCTL_R & ~0xFF) | 0x11;
    GPIO_PORTA_DEN_R |= 0x03;
}

void UART0_SendChar(char c)
{
    while (UART0_FR_R & 0x20) {}
    UART0_DR_R = (uint8_t)c;
}

void UART0_SendString(const char *s)
{
    while (*s) UART0_SendChar(*s++);
}

void Debug_GPIO_Init(void)
{
    SYSCTL_RCGCGPIO_R |= (1 << 5); /* Port F */
    while ((SYSCTL_PRGPIO_R & (1 << 5)) == 0) {}
    GPIO_PORTF_DIR_R |= (1 << 1);
    GPIO_PORTF_DEN_R |= (1 << 1);
    GPIO_PORTF_DATA_R &= ~(1 << 1);
}
void Debug_Toggle(void) { GPIO_PORTF_DATA_R ^= (1 << 1); }


void ADC0_Init_TimerTrigger(void)
{
    /* enable Port E and ADC0 */
    SYSCTL_RCGCGPIO_R |= (1 << 4);
    SYSCTL_RCGCADC_R |= 1;
    while ((SYSCTL_PRGPIO_R & (1 << 4)) == 0) {}

    /* PE3 analog */
    GPIO_PORTE_AFSEL_R |= (1 << 3);
    GPIO_PORTE_DEN_R &= ~(1 << 3);
    GPIO_PORTE_AMSEL_R |= (1 << 3);

    /* ADC config */
    ADC0_PC_R = 1;
    ADC0_SSPRI_R = 0x0123; /* priority */

    ADC0_ACTSS_R &= ~0x08; /* disable SS3 */
    ADC0_EMUX_R = (ADC0_EMUX_R & ~0xF000) | 0x5000; /* timer trigger for SS3 */

    ADC0_SSMUX3_R = 0;     /* AIN0 (PE3) */
    ADC0_SSCTL3_R = 0x06;  /* IE0 | END0 */

    ADC0_IM_R |= (1 << 3);    /* enable SS3 interrupt */
    NVIC_EN0_R |= (1 << 17);  /* NVIC ADC0 SS3 */

    ADC0_ACTSS_R |= 0x08;     /* enable SS3 */
}

/* ---------- Timer0A for sampling ---------- */
void Timer0A_Init(void)
{
    SYSCTL_RCGCTIMER_R |= 1;
    while ((SYSCTL_PRTIMER_R & 1) == 0) {}

    TIMER0_CTL_R &= ~1;      /* disable Timer A while configuring */
    TIMER0_CFG_R = 0;        /* 32-bit */
    TIMER0_TAMR_R = 0x02;    /* periodic */

    TIMER0_TAILR_R = (SYSCLK / (uint32_t)SAMPLING_FREQ) - 1;
    TIMER0_TAPR_R = 0;

    TIMER0_CTL_R |= (1 << 5);
    TIMER0_CTL_R |= 1;        /* start Timer0A */
}

/* ---------- ADC ISR (SS3) ---------- */
void ADC0Seq3_Handler(void)
{
    ADC0_ISC_R = 0x08; /* clear interrupt */

    adcBuffer[sampleIndex] = ADC0_SSFIFO3_R & 0x0FFF;
    sampleIndex++;

    if (sampleIndex >= SAMPLE_COUNT) {
        sampleIndex = 0;
        samplingDone = 1;
    }
}

static inline float adc_counts_to_volts(uint16_t c)
{
    return ((float)c / 4096.0f) * 3.3f; /* ADC 12-bit, Vref=3.3 */
}

void ComputeFFT_and_Print(void)
{
    int i, h;
    char buf[128];

    float adc_min = 1e9f, adc_max = -1e9f;
    for (i = 0; i < SAMPLE_COUNT; ++i) {
        input_adc_volts[i] = adc_counts_to_volts(adcBuffer[i]);
        if (input_adc_volts[i] < adc_min) adc_min = input_adc_volts[i];
        if (input_adc_volts[i] > adc_max) adc_max = input_adc_volts[i];
    }

    float adc_pp = adc_max - adc_min;
    float adc_peak = adc_pp * 0.5f;
    float adc_offset = 0.5f * (adc_max + adc_min);

    float attenuation = adc_peak / KNOWN_SEC_PEAK; /* ADC-peak = attenuation * Vsec_peak */

    /* Guard against zero */
    if (attenuation < 1e-9f) attenuation = 1e-9f;


    const float PRIMARY_SCALE = 230.0f / 12.0f;

    for (i = 0; i < SAMPLE_COUNT; ++i) {
        float vadc = input_adc_volts[i];
        float vsec = (vadc - adc_offset) / attenuation;
        input_grid_volts[i] = vsec * PRIMARY_SCALE;
    }


    arm_rfft_fast_instance_f32 S;
    arm_rfft_fast_init_f32(&S, SAMPLE_COUNT);
    arm_rfft_fast_f32(&S, input_grid_volts, fft_output, 0);

    /* 5) Compute magnitude array */
    for (i = 0; i < SAMPLE_COUNT/2; ++i) {
        float32_t re = fft_output[2*i];
        float32_t im = fft_output[2*i + 1];
        magnitude[i] = sqrtf(re*re + im*im);
    }

    /* 6) Print calibration stats */
    sprintf(buf, "\r\n--- ADC stats ---\r\n");
    UART0_SendString(buf);
    sprintf(buf, "adc_min = %.5f V, adc_max = %.5f V\r\n", adc_min, adc_max); UART0_SendString(buf);
    sprintf(buf, "adc_pp = %.5f V, adc_peak = %.5f V, adc_offset = %.5f V\r\n", adc_pp, adc_peak, adc_offset); UART0_SendString(buf);
    sprintf(buf, "derived attenuation (ADCpeak / SecPeak) = %.6f (Vadc/Vsec)\r\n", attenuation); UART0_SendString(buf);
    sprintf(buf, "PRIMARY_SCALE (sec->pri) = %.6f\r\n", PRIMARY_SCALE); UART0_SendString(buf);

    /* 7) Print first 50 FFT bins (raw + Vrms) for primary (mains) */
    UART0_SendString("\r\n--- FFT bins (first 50) ---\r\n");
    float binWidth = SAMPLING_FREQ / (float)SAMPLE_COUNT;
    float scale_to_vrms = (2.0f / (float)SAMPLE_COUNT) / sqrtf(2.0f); /* mag -> Vrms for a pure tone */
    for (i = 0; i < 50 && i < (SAMPLE_COUNT/2); ++i) {
        float vrms = magnitude[i] * scale_to_vrms;
        sprintf(buf, "Bin %3d (%.1f Hz): raw=%.5f, Vrms=%.6f\r\n", i, i * binWidth, magnitude[i], vrms);
        UART0_SendString(buf);
    }

    UART0_SendString("\r\n===== Harmonic Analysis (PRIMARY Vrms) =====\r\n");
    float fundVrms = 0.0f;
    float harmSumSq = 0.0f;
    for (h = 1; h <= 25; ++h) {
        int bin = (int)((FUND_FREQ * (float)h) / binWidth + 0.5f);
        if (bin < 1) bin = 1;
        if (bin >= SAMPLE_COUNT/2) bin = SAMPLE_COUNT/2 - 1;
        float Vrms = magnitude[bin] * scale_to_vrms;
        sprintf(buf, "%2d: %4d Hz -> %.6f Vrms\r\n", h, (int)(FUND_FREQ * (float)h), Vrms);
        UART0_SendString(buf);
        if (h == 1) fundVrms = Vrms; else harmSumSq += Vrms * Vrms;
    }
    if (fundVrms < 1e-12f) fundVrms = 1e-12f;
    sprintf(buf, "THD = %.4f %%\r\n", (sqrtf(harmSumSq) / fundVrms) * 100.0f);
    UART0_SendString(buf);
}

/* ---------- MAIN ---------- */
int main(void)
{
    UART0_Init();
    Debug_GPIO_Init();
    ADC0_Init_TimerTrigger();
    Timer0A_Init();

    UART0_SendString("Grid FFT Analyzer (auto-calibrate) Ready...\r\n");

    while (1) {
        if (samplingDone) {
            samplingDone = 0;
            Debug_Toggle();
            ComputeFFT_and_Print();
            Debug_Toggle();
        }
    }
    return 0;
}
