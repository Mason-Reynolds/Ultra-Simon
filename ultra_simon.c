#include <stdio.h>
#include <stdlib.h>
#include "ST7735_TFT.h"
#include "hardware/spi.h"
#include "hardware/adc.h"
#include "hardware/timer.h"
#include "hardware/pwm.h"
#include "hardware/clocks.h"
#include "pico/time.h"
#include "math.h"
#include "hw.h"

// definitions of the GPIO pins for each feature

#define BB_GP 28
#define RB_GP 4
#define YB_GP 15
#define GB_GP 22
#define BL_GP 27
#define RL_GP 5
#define YL_GP 14
#define GL_GP 26
#define RST_GP 16
#define TRST_GP 12
#define TCS_GP 9
#define TDC_GP 13
#define TDIN_GP 11
#define TCLK_GP 10
#define SPK_GP 0
#define BUTTON_NOTE_MS 120u
#define RHYTHM_DEBOUNCE_US 20000u
#define PWM_DIVIDER 64u
#define ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))

// Button frequencies are in millihertz and ordered B, G, Y, R.
static const uint32_t button_notes[] = {261626, 293664, 329628, 349228}; // B, G, Y, R order
// important values

volatile uint64_t fallTim = 0;
volatile uint64_t riseTim = 0;
volatile uint64_t totalTim = 0;
volatile int SHigh = 0;
volatile int THigh = 0;
volatile int RHigh = 0;
volatile int LHigh = 0;
volatile bool started = false;
volatile bool received = false;
volatile bool ready = false;
volatile bool wrong = false;
volatile bool light = false;
volatile bool secondMessage = false;
volatile int currSeq[50] = {0};                         // store the sequence for a game
static int buttonsGp[4] = {BB_GP, GB_GP, YB_GP, RB_GP}; // left-to-right: B, G, Y, R
static int lightsGp[4] = {RL_GP, GL_GP, BL_GP, YL_GP};  // rgby order
static char namesGp[4] = {'R', 'G', 'B', 'Y'};
char buf[32];
char buf2[32];
static unsigned int audio_slice;
static alarm_id_t button_alarm;

static void button_gpio_irq(uint gpio, uint32_t events);
static void sound_button_play(uint8_t button, uint16_t duration_ms);

static void init()
{
    gpio_init(BL_GP);
    gpio_init(RL_GP);
    gpio_init(GL_GP);
    gpio_init(YL_GP);
    gpio_init(BB_GP);
    gpio_init(RB_GP);
    gpio_init(GB_GP);
    gpio_init(YB_GP);
    gpio_init(RST_GP);
    gpio_init(SPK_GP);
    gpio_set_dir(BL_GP, GPIO_OUT);
    gpio_set_dir(RL_GP, GPIO_OUT);
    gpio_set_dir(GL_GP, GPIO_OUT);
    gpio_set_dir(YL_GP, GPIO_OUT);
    gpio_set_dir(RST_GP, GPIO_IN);
    gpio_set_dir(BB_GP, GPIO_IN);
    gpio_set_dir(RB_GP, GPIO_IN);
    gpio_set_dir(GB_GP, GPIO_IN);
    gpio_set_dir(YB_GP, GPIO_IN);
    gpio_pull_down(BB_GP);
    gpio_pull_down(RB_GP);
    gpio_pull_down(YB_GP);
    gpio_pull_down(GB_GP);
    gpio_pull_down(RST_GP);
    gpio_init(SPK_GP);
    gpio_set_dir(SPK_GP, GPIO_OUT);
    gpio_set_drive_strength(SPK_GP, GPIO_DRIVE_STRENGTH_12MA);
    gpio_put(SPK_GP, false);
    audio_slice = pwm_gpio_to_slice_num(SPK_GP);
    gpio_set_irq_enabled_with_callback(BB_GP, GPIO_IRQ_EDGE_RISE, true, button_gpio_irq);
    gpio_set_irq_enabled(RB_GP, GPIO_IRQ_EDGE_RISE, true);
    gpio_set_irq_enabled(GB_GP, GPIO_IRQ_EDGE_RISE, true);
    gpio_set_irq_enabled(YB_GP, GPIO_IRQ_EDGE_RISE, true);
    spi_init(spi1, 1000 * 1000);
    gpio_set_function(TCLK_GP, GPIO_FUNC_SPI);
    gpio_set_function(TDIN_GP, GPIO_FUNC_SPI);
    tft_spi_init();
}

static void mute(void)
{
    gpio_put(SPK_GP, false);
    pwm_set_enabled(audio_slice, false);
}

static int64_t stop_button_tone(alarm_id_t alarm, void *user_data)
{
    (void)alarm;
    (void)user_data;
    button_alarm = 0;
    mute();
    return 0;
}

static void button_gpio_irq(uint gpio, uint32_t events)
{
    if (!(events & GPIO_IRQ_EDGE_RISE))
        return;

    for (uint8_t button = 0; button < ARRAY_COUNT(buttonsGp); ++button)
    {
        if (gpio == (uint)buttonsGp[button])
        {
            sound_button_play(button, BUTTON_NOTE_MS);
            return;
        }
    }
}

static void start_tone(uint32_t frequency_mhz)
{
    mute();
    uint64_t numerator = (uint64_t)clock_get_hz(clk_sys) * 1000u;
    uint64_t denominator = (uint64_t)PWM_DIVIDER * frequency_mhz;
    uint64_t period = (numerator + denominator / 2u) / denominator;
    if (period < 2u || period > 65536u)
    {
        return; // Unsupported clock/frequency combination: remain silent.
    }

    // Reinitialize while disconnected so old buffered compare/wrap values
    // cannot leak into the beginning of a new note.
    pwm_config config = pwm_get_default_config();
    pwm_config_set_clkdiv(&config, (float)PWM_DIVIDER);
    pwm_config_set_wrap(&config, (uint16_t)(period - 1u));
    pwm_init(audio_slice, &config, false);
    pwm_set_gpio_level(SPK_GP, (uint16_t)(period / 2u));
    gpio_set_function(SPK_GP, GPIO_FUNC_PWM);
    pwm_set_enabled(audio_slice, true);
}

void sound_stop(void)
{
    if (button_alarm > 0)
    {
        cancel_alarm(button_alarm);
        button_alarm = 0;
    }
    mute();
}

static void sound_button_play(uint8_t button, uint16_t duration_ms)
{
    if (button >= ARRAY_COUNT(button_notes))
        return;
    sound_stop();
    start_tone(button_notes[button]);
    // A zero duration leaves the tone running until sound_stop().
    if (duration_ms > 0)
        button_alarm = add_alarm_in_ms(duration_ms, stop_button_tone, NULL, true);
}

// Include the main Simon game here
void mainSimon()
{
    drawText(5, 10, "Welcome To", ST7735_WHITE, ST7735_BLACK, 2);
    sleep_ms(500);
    drawText(5, 30, "SIMON", ST7735_CYAN, ST7735_BLACK, 2);
    sleep_ms(100);
    drawText(5, 50, "COWELL!", ST7735_CYAN, ST7735_BLACK, 2);
    sleep_ms(500);
    drawText(5, 70, "Press almost any", ST7735_MAGENTA, ST7735_BLACK, 1);
    drawText(5, 80, "button to play", ST7735_MAGENTA, ST7735_BLACK, 1);

    while (!gpio_get(BB_GP) && !gpio_get(RB_GP) && !gpio_get(GB_GP) && !gpio_get(YB_GP))
    {
    }

    fillScreen(ST7735_BLACK);

    for (int k = 0; k < 50; ++k)
    {
        currSeq[k] = rand() % 4; // fill the sequence queue with 50 inputs selected randomly from the GPIO array
    }

    int round;

    for (round = 1; round <= 50; ++round)
    {
        drawText(5, 10, "Simon Cowell Says...", ST7735_MAGENTA, ST7735_BLACK, 1);
        sleep_ms(800);

        for (int i = 0; i < round; ++i)
        {
            // print namesGp[currSeq[i]] to the screen in the color it represents, overwrite after every print, sleep for .5 sec
            // also, play the button's representative sound and flash its corresponding LED
            if (currSeq[i] == 0)
            {
                gpio_put(BL_GP, 1);
                drawText(5, 50, "BLUE", ST7735_BLUE, ST7735_BLACK, 2);
                sound_button_play(0, 300);
                sleep_ms(300);
                gpio_put(BL_GP, 0);
                fillScreen(ST7735_BLACK);
                sleep_ms(100);
            }
            else if (currSeq[i] == 1)
            {
                gpio_put(GL_GP, 1);
                drawText(5, 50, "GREEN", ST7735_GREEN, ST7735_BLACK, 2);
                sound_button_play(1, 300);
                sleep_ms(300);
                gpio_put(GL_GP, 0);
                fillScreen(ST7735_BLACK);
                sleep_ms(100);
            }
            else if (currSeq[i] == 2)
            {
                gpio_put(RL_GP, 1);
                drawText(5, 50, "RED", ST7735_RED, ST7735_BLACK, 2);
                sound_button_play(3, 300);
                sleep_ms(300);
                gpio_put(RL_GP, 0);
                fillScreen(ST7735_BLACK);
                sleep_ms(100);
            }
            else if (currSeq[i] == 3)
            {
                gpio_put(YL_GP, 1);
                drawText(5, 50, "YELLOW", ST7735_YELLOW, ST7735_BLACK, 2);
                sound_button_play(2, 300);
                sleep_ms(300);
                gpio_put(YL_GP, 0);
                fillScreen(ST7735_BLACK);
                sleep_ms(100);
            }
        }

        for (int i = 0; i < round; ++i)
        {
            drawText(5, 50, "Your Turn:", ST7735_CYAN, ST7735_BLACK, 2);

            while (!gpio_get(BB_GP) && !gpio_get(RB_GP) && !gpio_get(GB_GP) && !gpio_get(YB_GP) && !gpio_get(RST_GP))
            {
            }

            if (gpio_get(RST_GP))
            {
                return;
            }

            if (gpio_get(BB_GP))
            {
                if (currSeq[i] == 0)
                {
                }
                else
                {
                    wrong = true;
                    // break;
                }
                sleep_ms(10);
            }
            while (gpio_get(BB_GP))
            {
            }
            if (gpio_get(GB_GP))
            {
                if (currSeq[i] == 1)
                {
                }
                else
                {
                    wrong = true;
                    // break;
                }
                sleep_ms(10);
            }
            while (gpio_get(GB_GP))
            {
            }
            if (gpio_get(RB_GP))
            {
                if (currSeq[i] == 2)
                {
                }
                else
                {
                    wrong = true;
                    // break;
                }
                sleep_ms(10);
            }
            while (gpio_get(RB_GP))
            {
            }
            if (gpio_get(YB_GP))
            {
                if (currSeq[i] == 3)
                {
                }
                else
                {
                    wrong = true;
                    // break;
                }
                sleep_ms(10);
            }
            while (gpio_get(YB_GP))
            {
            }
            if (wrong == true)
            {
                break;
            }

            sleep_ms(100);
        }
        if (wrong == true)
        {
            fillScreen(ST7735_BLACK);
            drawText(5, 10, "You look a little", ST7735_RED, ST7735_BLACK, 1);
            drawText(5, 20, "odd, your dancing is", ST7735_RED, ST7735_BLACK, 1);
            drawText(5, 30, "terrible, the sing-", ST7735_RED, ST7735_BLACK, 1);
            drawText(5, 40, "ing was horrendous,", ST7735_RED, ST7735_BLACK, 1);
            drawText(5, 50, "and you look like", ST7735_RED, ST7735_BLACK, 1);
            drawText(5, 60, "one of those", ST7735_RED, ST7735_BLACK, 1);
            drawText(5, 70, "creatures that live", ST7735_RED, ST7735_BLACK, 1);
            drawText(5, 80, "in the jungle with", ST7735_RED, ST7735_BLACK, 1);
            drawText(5, 90, "the massive eyes.", ST7735_RED, ST7735_BLACK, 1);
            drawText(15, 110, "-Simon Cowell", ST7735_RED, ST7735_BLACK, 1);

            round -= 1;

            sprintf(buf, "Score: %d", round);

            drawText(5, 130, buf, ST7735_CYAN, ST7735_BLACK, 1);

            gpio_put(BL_GP, 1);
            gpio_put(RL_GP, 1);
            gpio_put(GL_GP, 1);
            gpio_put(YL_GP, 1);
            sleep_ms(1000);
            gpio_put(BL_GP, 0);
            gpio_put(RL_GP, 0);
            gpio_put(GL_GP, 0);
            gpio_put(YL_GP, 0);
            wrong = false;

            while (!gpio_get(BB_GP) && !gpio_get(RB_GP) && !gpio_get(GB_GP) && !gpio_get(YB_GP))
            {
            }
            fillScreen(ST7735_BLACK);
            if (round > SHigh)
            {
                SHigh = round;
            }
            break;
        }

        else if (wrong != true)
        {
            drawText(5, 50, "Good, Next", ST7735_MAGENTA, ST7735_BLACK, 2);
            sleep_ms(1000);
            fillScreen(ST7735_BLACK);
        }
        // print round
        if (round >= 50 && !wrong)
        {
            drawText(5, 50, "Just Kidding!", ST7735_CYAN, ST7735_BLACK, 1);
            drawText(5, 60, "You Win!", ST7735_CYAN, ST7735_BLACK, 2);
            sleep_ms(5000);
            fillScreen(ST7735_BLACK);
            SHigh = 50;
            return;
        }
    }
}

// Include the reaction time game here
void timinSimon()
{
    gpio_set_irq_enabled(YB_GP, GPIO_IRQ_EDGE_RISE, false);
    drawText(5, 10, "Welcome To", ST7735_WHITE, ST7735_BLACK, 2);
    sleep_ms(500);
    drawText(5, 30, "EDUARDO", ST7735_CYAN, ST7735_BLACK, 2);
    sleep_ms(100);
    drawText(5, 50, "BROS!", ST7735_CYAN, ST7735_BLACK, 2);
    sleep_ms(500);
    drawText(5, 70, "Press any button to play.", ST7735_MAGENTA, ST7735_BLACK, 1);

    while (!gpio_get(BB_GP) && !gpio_get(RB_GP) && !gpio_get(GB_GP) && !gpio_get(YB_GP))
    {
    }

    for (int k = 0; k < 25; ++k)
    {
        currSeq[k] = rand() % 3; // fill the sequence queue with 50 randomly selected time lengths from a set of 3
    }

    int round;

    for (round = 1; round <= 25; ++round)
    {
        fillScreen(ST7735_BLACK);
        drawText(5, 50, "Listen...", ST7735_YELLOW, ST7735_BLACK, 2);

        for (int i = 0; i < round; ++i)
        {
            // print namesGp[currSeq[i]] to the screen in the color it represents, overwrite after every print, sleep for .5 sec
            // also, play the button's representative sound and flash its corresponding LED
            if (currSeq[i] == 0)
            {
                gpio_put(YL_GP, 1);
                sound_button_play(2, 500);
                sleep_ms(500);
                gpio_put(YL_GP, 0);
                sleep_ms(800);
            }
            else if (currSeq[i] == 1)
            {
                gpio_put(YL_GP, 1);
                sound_button_play(2, 1000);
                sleep_ms(1000);
                gpio_put(YL_GP, 0);
                sleep_ms(800);
            }
            else if (currSeq[i] == 2)
            {
                gpio_put(YL_GP, 1);
                sound_button_play(2, 1500);
                sleep_ms(1500);
                gpio_put(YL_GP, 0);
                sleep_ms(800);
            }
        }

        fillScreen(ST7735_BLACK);
        drawText(5, 50, "Press the", ST7735_WHITE, ST7735_BLACK, 1);
        drawText(5, 60, "Yellow", ST7735_YELLOW, ST7735_BLACK, 2);
        drawText(5, 80, "Button in the same", ST7735_WHITE, ST7735_BLACK, 1);
        drawText(5, 90, "combination of lengths.", ST7735_WHITE, ST7735_BLACK, 1);

        for (int i = 0; i < round; ++i)
        {
            while (!gpio_get(YB_GP) && !gpio_get(RST_GP))
            {
                sleep_us(500);
            }

            if (gpio_get(RST_GP))
            {
                sound_stop();
                gpio_set_irq_enabled(YB_GP, GPIO_IRQ_EDGE_RISE, true);
                return;
            }

            uint64_t press_candidate = 0;
            while (true)
            {
                uint64_t now = time_us_64();
                if (gpio_get(YB_GP))
                {
                    if (press_candidate == 0)
                        press_candidate = now;
                    else if (now - press_candidate >= RHYTHM_DEBOUNCE_US)
                        break;
                }
                else
                {
                    press_candidate = 0;
                }
                sleep_us(500);
            }

            riseTim = press_candidate;
            sound_button_play(2, 0);

            uint64_t release_candidate = 0;
            while (true)
            {
                uint64_t now = time_us_64();
                if (!gpio_get(YB_GP))
                {
                    if (release_candidate == 0)
                        release_candidate = now;
                    else if (now - release_candidate >= RHYTHM_DEBOUNCE_US)
                        break;
                }
                else
                {
                    release_candidate = 0;
                }
                sleep_us(500);
            }

            fallTim = release_candidate;
            sound_stop();

            totalTim = fallTim - riseTim;

            if (totalTim > 250000 && totalTim < 750000 && currSeq[i] == 0)
            {
            }
            else if (totalTim > 750000 && totalTim < 1250000 && currSeq[i] == 1)
            {
            }
            else if (totalTim > 1250000 && totalTim < 1750000 && currSeq[i] == 2)
            {
            }
            else
            {
                wrong = true;
            }

            sleep_ms(250);
        }
        if (wrong == true)
        {
            fillScreen(ST7735_BLACK);
            drawText(5, 10, "Oh, Robert, I'm", ST7735_RED, ST7735_BLACK, 1);
            drawText(5, 20, "afraid you just", ST7735_RED, ST7735_BLACK, 1);
            drawText(5, 30, "killed my favorite", ST7735_RED, ST7735_BLACK, 1);
            drawText(5, 40, "song of all time.", ST7735_RED, ST7735_BLACK, 1);
            drawText(15, 60, "-Simon Cowell", ST7735_RED, ST7735_BLACK, 1);

            round -= 1;

            sprintf(buf, "Score: %d", round);

            drawText(5, 130, buf, ST7735_CYAN, ST7735_BLACK, 1);

            gpio_put(BL_GP, 1);
            gpio_put(RL_GP, 1);
            gpio_put(GL_GP, 1);
            gpio_put(YL_GP, 1);
            sleep_ms(1000);
            gpio_put(BL_GP, 0);
            gpio_put(RL_GP, 0);
            gpio_put(GL_GP, 0);
            gpio_put(YL_GP, 0);

            while (!gpio_get(BB_GP) && !gpio_get(RB_GP) && !gpio_get(GB_GP) && !gpio_get(YB_GP))
            {
            }
            if (round - 1 > THigh)
            {
                THigh = round;
            }
            wrong = false;
            break;
        }
        else if (wrong == false)
        {
            fillScreen(ST7735_BLACK);
            drawText(5, 50, "Good, Next", ST7735_CYAN, ST7735_BLACK, 2);
            sleep_ms(800);
        }
        // print round
        if (round >= 25 && !wrong)
        {
            fillScreen(ST7735_BLACK);
            drawText(5, 50, "Gee Willikers!", ST7735_CYAN, ST7735_BLACK, 1);
            drawText(5, 60, "You're too good!", ST7735_CYAN, ST7735_BLACK, 1);
            sleep_ms(3000);
            fillScreen(ST7735_BLACK);
            THigh = 25;
            sound_stop();
            gpio_set_irq_enabled(YB_GP, GPIO_IRQ_EDGE_RISE, true);
            return;
        }
    }
    gpio_set_irq_enabled(YB_GP, GPIO_IRQ_EDGE_RISE, true);
}

void resetReaction()
{
    received = false;
    started = true;
    wrong = false;
}

void reactionGame()
{
    fillScreen(ST7735_BLACK);
    drawText(5, 10, "Welcome To", ST7735_WHITE, ST7735_BLACK, 2);
    sleep_ms(500);
    drawText(5, 30, "MONKEY", ST7735_CYAN, ST7735_BLACK, 2);
    sleep_ms(100);
    drawText(5, 50, "KONG!", ST7735_CYAN, ST7735_BLACK, 2);
    sleep_ms(500);
    drawText(5, 70, "Press any button to play.", ST7735_MAGENTA, ST7735_BLACK, 1);
    while (!gpio_get(BB_GP) && !gpio_get(RB_GP) && !gpio_get(GB_GP) && !gpio_get(YB_GP))
    {
    }
    fillScreen(ST7735_BLACK);

    uint8_t score = 0;             // The number of rounds completed
    uint8_t type = 1;              // If multiple game modes are used, this can designate them.
    uint64_t fastestTime = 500000; // Keep track of the fastest time, might end up being stored
    uint64_t slowestTime = 0;      // Keep track of the slowest time, might end up being stored
    uint8_t button;                // Which color lights up?
    riseTim = 0;
    fallTim = 0;
    totalTim = 0;

    uint64_t ScoreTime = 1000000; // 1 s initial window, approaches 200 ms

    while (started)
    {

        resetReaction();
        if (type == 1)
        {

            // General game loop:
            // Leadup
            // didReset = false;
            while (gpio_get(BB_GP) || gpio_get(GB_GP) || gpio_get(YB_GP) || gpio_get(RB_GP))
            {
            }
            sleep_ms(500);
            fillScreen(ST7735_BLACK);
            drawText(10, 60, "5", ST7735_BLUE, ST7735_BLACK, 2);
            sleep_ms(500);
            drawText(10, 60, "4", ST7735_GREEN, ST7735_BLACK, 2);
            sleep_ms(500);
            drawText(10, 60, "3", ST7735_RED, ST7735_BLACK, 2);
            sleep_ms(500);
            drawText(10, 60, "2", ST7735_YELLOW, ST7735_BLACK, 2);
            sleep_ms(500);
            drawText(10, 60, "1", ST7735_WHITE, ST7735_BLACK, 2);
            sleep_ms(500);
            // execute the rest:
            button = (rand() % 4) + 1;
            riseTim = time_us_64();
            totalTim = 0;
            fallTim = 0;

            while (!received)
            {

                switch (button)
                {
                case 1:
                    gpio_put(BL_GP, 1);
                    gpio_put(GL_GP, 0);
                    gpio_put(RL_GP, 0);
                    gpio_put(YL_GP, 0);
                    while (!gpio_get(BB_GP) && !gpio_get(GB_GP) && !gpio_get(YB_GP) && !gpio_get(RB_GP) && !gpio_get(RST_GP))
                    {
                    }
                    if (gpio_get(BB_GP))
                    {
                        // Sucess
                        fallTim = time_us_64();
                        received = true;
                        ++RHigh;
                    }
                    break;
                case 2:
                    gpio_put(GL_GP, 1);
                    gpio_put(BL_GP, 0);
                    gpio_put(YL_GP, 0);
                    gpio_put(RL_GP, 0);
                    while (!gpio_get(BB_GP) && !gpio_get(GB_GP) && !gpio_get(YB_GP) && !gpio_get(RB_GP) && !gpio_get(RST_GP))
                    {
                    }
                    if (gpio_get(GB_GP))
                    {
                        // Success
                        fallTim = time_us_64();
                        received = true;
                        ++RHigh;
                    }
                    break;
                case 3:
                    gpio_put(RL_GP, 1);
                    gpio_put(BL_GP, 0);
                    gpio_put(GL_GP, 0);
                    gpio_put(YL_GP, 0);
                    while (!gpio_get(BB_GP) && !gpio_get(GB_GP) && !gpio_get(YB_GP) && !gpio_get(RB_GP) && !gpio_get(RST_GP))
                    {
                    }
                    if (gpio_get(RB_GP))
                    {
                        // Success
                        fallTim = time_us_64();
                        received = true;
                        ++RHigh;
                    }
                    break;
                case 4:
                    gpio_put(YL_GP, 1);
                    gpio_put(BL_GP, 0);
                    gpio_put(GL_GP, 0);
                    gpio_put(RL_GP, 0);
                    while (!gpio_get(BB_GP) && !gpio_get(GB_GP) && !gpio_get(YB_GP) && !gpio_get(RB_GP) && !gpio_get(RST_GP))
                    {
                    }
                    if (gpio_get(YB_GP))
                    {
                        // Succcess
                        fallTim = time_us_64();
                        received = true;
                        ++RHigh;
                    }
                    break;
                default:
                    gpio_put(GL_GP, 0);
                    gpio_put(BL_GP, 0);
                    gpio_put(YL_GP, 0);
                    gpio_put(RL_GP, 0);
                    break;
                }
                if ((gpio_get(BB_GP) || gpio_get(GB_GP) || gpio_get(YB_GP) || gpio_get(RB_GP)) && !received)
                {
                    // Fail
                    received = true;
                    fallTim = riseTim + ScoreTime + 1;
                }
                if (gpio_get(RST_GP))
                {
                    return;
                }
            }

            while (gpio_get(BB_GP) || gpio_get(GB_GP) || gpio_get(YB_GP) || gpio_get(RB_GP))
            {
            }

            gpio_put(GL_GP, 0);
            gpio_put(BL_GP, 0);
            gpio_put(YL_GP, 0);
            gpio_put(RL_GP, 0);
            fillScreen(ST7735_BLACK);

            totalTim = fallTim - riseTim;
            if (totalTim > slowestTime)
            {
                slowestTime = totalTim;
            }
            if (totalTim < fastestTime)
            {
                fastestTime = totalTim;
            }

            if (totalTim <= ScoreTime)
            {
                sprintf(buf, "%u", totalTim);
                score++;
                sprintf(buf2, "%u", score);

                // Actual display
                drawText(10, 60, "Your time:", ST7735_WHITE, ST7735_BLACK, 1);
                drawText(10, 80, buf, ST7735_WHITE, ST7735_BLACK, 1);
                sleep_ms(1000);
                drawText(10, 100, "Score:", ST7735_WHITE, ST7735_BLACK, 1);
                drawText(10, 120, buf2, ST7735_WHITE, ST7735_BLACK, 1);
                sleep_ms(4000);
                // Keep 80% of the remaining gap to 200 ms after each success.
                ScoreTime = 200000u + (ScoreTime - 200000u) * 4u / 5u;
            }
            else if(totalTim >ScoreTime){
                sprintf(buf, "%u", totalTim);
                sprintf(buf2, "%u", ScoreTime);
                fillScreen(ST7735_BLACK);
                drawText(10, 60, "Your Time:", ST7735_WHITE, ST7735_BLACK, 1);
                drawText(10, 80, buf, ST7735_WHITE, ST7735_BLACK, 1);
                drawText(10, 100, "Expected Time:", ST7735_WHITE, ST7735_BLACK, 1);
                drawText(10, 120, buf2, ST7735_WHITE, ST7735_BLACK, 1);
                sleep_ms(4000);
                wrong = true;
            }
            else
            {
                wrong = true;
            }

            if (score >= 25 && !wrong)
            {
                // Display a win screen
                fillScreen(ST7735_BLACK);
                drawText(10, 60, "Congradulations", ST7735_WHITE, ST7735_BLACK, 2);
                drawText(10, 80, "You Win!", ST7735_WHITE, ST7735_BLACK, 2);

                sleep_ms(500);

                sprintf(buf, "%u", fastestTime);
                sprintf(buf2, "%u", slowestTime);

                drawText(5, 100, "Fastest Time:", ST7735_WHITE, ST7735_BLACK, 1);
                drawText(5, 110, buf, ST7735_WHITE, ST7735_BLACK, 1);

                sleep_ms(500);

                drawText(5, 140, "Slowest Time:", ST7735_WHITE, ST7735_BLACK, 1);
                drawText(5, 150, buf2, ST7735_WHITE, ST7735_BLACK, 1);

                sleep_ms(5000);

                started = false;
                // Go back to main menu
            }
            else if (wrong)
            {
                fillScreen(ST7735_BLACK);
                drawText(10, 60, "Too Bad", ST7735_WHITE, ST7735_BLACK, 2);
                drawText(10, 80, "You Lost!", ST7735_WHITE, ST7735_BLACK, 2);

                sleep_ms(500);

                sprintf(buf, "%u", fastestTime);
                sprintf(buf2, "%u", slowestTime);

                drawText(5, 100, "Fastest Time:", ST7735_WHITE, ST7735_BLACK, 1);
                drawText(5, 110, buf, ST7735_WHITE, ST7735_BLACK, 1);

                sleep_ms(500);

                drawText(5, 140, "Slowest Time:", ST7735_WHITE, ST7735_BLACK, 1);
                drawText(5, 150, buf2, ST7735_WHITE, ST7735_BLACK, 1);

                sleep_ms(5000);

                started = false;
            }
        }
    }
}



void hiScores()
{
    fillScreen(ST7735_BLACK);
    drawText(5, 10, "High Scores", ST7735_WHITE, ST7735_BLACK, 1);
    drawText(5, 20, "Simon Cowell", ST7735_YELLOW, ST7735_BLACK, 1);
    sprintf(buf, "Score: %d", SHigh);
    drawText(5, 30, buf, ST7735_YELLOW, ST7735_BLACK, 1);
    drawText(5, 50, "Eduardo Bros", ST7735_RED, ST7735_BLACK, 1);
    sprintf(buf, "Score: %d", THigh);
    drawText(5, 60, buf, ST7735_RED, ST7735_BLACK, 1);
    drawText(5, 80, "Monkey Kong", ST7735_GREEN, ST7735_BLACK, 1);
    sprintf(buf, "Score: %d", RHigh);
    drawText(5, 90, buf, ST7735_GREEN, ST7735_BLACK, 1);
    drawText(5, 110, "Legend of Triangle", ST7735_BLUE, ST7735_BLACK, 1);
    sprintf(buf, "Score: %d", LHigh);
    drawText(5, 120, buf, ST7735_BLUE, ST7735_BLACK, 1);
    while (!gpio_get(RST_GP))
    {
    }
    if (gpio_get(RST_GP))
    {
        fillScreen(ST7735_BLACK);
        return;
    }
}

// Include the button timing game here
void lengthPress()
{
    int timelength = 0;
    (void)timelength;
}

void stateReset()
{
    wrong = false;
    for (int i = 0; i < 50; ++i)
    {
        currSeq[i] = 0;
    }
}

int main()
{
    stdio_init_all();

    init();
    TFT_BlackTab_Initialize();
    setTextWrap(true);
    fillScreen(ST7735_BLACK);
    fallTim = time_us_32();
    drawText(5, 10, "Welcome to", ST7735_WHITE, ST7735_BLACK, 1);
    drawText(5, 20, "RECREATION LAD", ST7735_WHITE, ST7735_BLACK, 1);
    drawText(5, 50, "Press any button to start", ST7735_WHITE, ST7735_BLACK, 1);
    while (!gpio_get(BB_GP) && !gpio_get(RB_GP) && !gpio_get(GB_GP) && !gpio_get(YB_GP)&& !gpio_get(RST_GP)){}
    riseTim = time_us_32();
    totalTim = riseTim - fallTim;
    srand((uint)totalTim);
    fillScreen(ST7735_BLACK);
    while (true)
    {
        drawText(5, 10, "RECREATION LAD", ST7735_WHITE, ST7735_BLACK, 1);
        drawText(5, 30, "Select an game:", ST7735_WHITE, ST7735_BLACK, 1);
        drawText(5, 50, "Simon Cowell", ST7735_YELLOW, ST7735_BLACK, 1);
        drawText(5, 70, "Eduardo Bros.", ST7735_RED, ST7735_BLACK, 1);
        drawText(5, 90, "Monkey Kong", ST7735_GREEN, ST7735_BLACK, 1);
        drawText(5, 110, "Legend of Triangle", ST7735_BLUE, ST7735_BLACK, 1);

        if (gpio_get(YB_GP))
        {
            fillScreen(ST7735_BLACK);
            mainSimon();
            fillScreen(ST7735_BLACK);
        }
        if (gpio_get(RB_GP))
        {
            fillScreen(ST7735_BLACK);
            timinSimon();
            fillScreen(ST7735_BLACK);
        }
        if (gpio_get(BB_GP))
        {
            LHigh += 1;
            hiScores();
        }
        if (gpio_get(GB_GP))
        {
            resetReaction();
            reactionGame();
            fillScreen(ST7735_BLACK);
        }
    }
}
