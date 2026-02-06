#include <stddef.h>
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "pico/util/queue.h"
#include "pico/sync.h"
#include "hardware/pio.h"
#include "hardware/clocks.h"
#include "hardware/uart.h"
#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/structs/bus_ctrl.h"

#include "glitcher.pio.h"

#define UART_ID         uart1
#define BAUD_RATE       115200
#define UART_TX_PIN     4
#define UART_RX_PIN     5
#define GLITCH_PIN      14
#define TRIGGER_PIN     15
#define LED_PIN         25

#define POPULATION_SIZE         24
#define MAX_GENERATIONS         100
#define ELITE_COUNT             3
#define TOURNAMENT_SIZE         4
#define STAGNATION_LIMIT        8

#define DELAY_CYCLES_MIN        1
#define DELAY_CYCLES_MAX        8192
#define FINE_PHASE_MIN          0
#define FINE_PHASE_MAX          31
#define PULSE_WIDTH_MIN         1
#define PULSE_WIDTH_MAX         128

#define BASE_MUTATION_RATE      0.15f
#define ADAPTIVE_MUTATION_BOOST 3.0f
#define CROSSOVER_RATE          0.7f

#define EXPLOITATION_THRESHOLD  5
#define EXPLOITATION_RADIUS     16

#define SCORE_RESET             0
#define SCORE_NO_CHANGE         1
#define SCORE_PARTIAL           5
#define SCORE_SUCCESS           100

#define SCORE_HEARTBEAT_FAIL    3
#define SCORE_CORRUPTED         2

typedef struct {
    uint32_t delay_cycles;
    uint32_t fine_phase;
    uint32_t pulse_width;
    uint32_t attempt_id;
} glitch_command_t;

typedef struct {
    uint32_t attempt_id;
    uint32_t response_code;
    uint32_t latency_cycles;
} glitch_result_t;

typedef enum {
    RESPONSE_TIMEOUT = 0,
    RESPONSE_NORMAL,
    RESPONSE_HEARTBEAT_FAIL,
    RESPONSE_PARTIAL,
    RESPONSE_SUCCESS,
    RESPONSE_CORRUPTED
} response_t;

typedef struct {
    uint32_t delay_cycles;
    uint32_t fine_phase;
    uint32_t pulse_width;
    int32_t  fitness;
    uint32_t evaluation_count;
} individual_t;

typedef struct {
    uint32_t generation;
    uint32_t attempt_id;
    uint32_t delay_cycles;
    uint32_t fine_phase;
    uint32_t pulse_width;
    int32_t  fitness;
    response_t response;
} glitch_record_t;

static queue_t cmd_queue;
static queue_t result_queue;
static volatile bool core0_ready = false;
static volatile bool exploit_found = false;
static PIO glitch_pio;
static uint glitch_sm;
static uint pio_offset;
#define GLITCH_MAP_SIZE 512
static glitch_record_t glitch_map[GLITCH_MAP_SIZE];
static volatile uint32_t glitch_map_count = 0;
static individual_t best_ever = {0, 0, 0, -1, 0};
static critical_section_t best_lock;
static uint32_t rng_state;

static inline uint32_t rng32(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

static inline float rng_float(void) {
    return (float)(rng32() & 0xFFFFFF) / (float)0xFFFFFF;
}

static inline uint32_t rng_range(uint32_t min, uint32_t max) {
    if (min >= max) return min;
    return min + (rng32() % (max - min + 1));
}

static inline int32_t rng_delta(int32_t radius) {
    if (radius <= 0) return 0;
    return (int32_t)(rng32() % (2 * radius + 1)) - radius;
}

static inline uint32_t clamp_u32(int32_t val, uint32_t min, uint32_t max) {
    if (val < (int32_t)min) return min;
    if (val > (int32_t)max) return max;
    return (uint32_t)val;
}

static void __not_in_flash_func(core0_glitch_driver)(void) {
    uint32_t save = save_and_disable_interrupts();
    (void)save;
    bus_ctrl_hw->priority = BUSCTRL_BUS_PRIORITY_PROC0_BITS;
    glitch_command_t cmd;
    glitch_result_t result;
    __sev();
    core0_ready = true;
    while (true) {
        while (!queue_try_remove(&cmd_queue, &cmd)) {
            tight_loop_contents();
        }
        pio_interrupt_clear(glitch_pio, 0);
        pio_sm_put_blocking(glitch_pio, glitch_sm, cmd.delay_cycles + cmd.fine_phase);
        pio_sm_put_blocking(glitch_pio, glitch_sm, cmd.pulse_width);
        while (!pio_interrupt_get(glitch_pio, 0)) {
            tight_loop_contents();
        }
        pio_interrupt_clear(glitch_pio, 0);
        result.attempt_id = cmd.attempt_id;
        result.latency_cycles = 0;
        result.response_code = RESPONSE_NORMAL;
        queue_add_blocking(&result_queue, &result);
    }
}

static response_t classify_uart_response(void) {
    uint64_t deadline = time_us_64() + 25000;
    char buffer[32];
    size_t buf_idx = 0;
    bool saw_data = false;
    while (time_us_64() < deadline) {
        if (uart_is_readable(UART_ID)) {
            char c = uart_getc(UART_ID);
            saw_data = true;
            if (c >= '0' && c <= '3') {
                switch (c) {
                    case '0': return RESPONSE_NORMAL;
                    case '1': return RESPONSE_HEARTBEAT_FAIL;
                    case '2': return RESPONSE_PARTIAL;
                    case '3': return RESPONSE_SUCCESS;
                }
            }
            if (c == '!') {
                return RESPONSE_SUCCESS;
            }
            if (buf_idx < sizeof(buffer) - 1) {
                buffer[buf_idx++] = c;
            }
        }
    }
    if (!saw_data) {
        return RESPONSE_TIMEOUT;
    }
    return RESPONSE_CORRUPTED;
}

static int32_t score_response(response_t response) {
    switch (response) {
        case RESPONSE_SUCCESS:        return SCORE_SUCCESS;
        case RESPONSE_PARTIAL:        return SCORE_PARTIAL;
        case RESPONSE_HEARTBEAT_FAIL: return SCORE_HEARTBEAT_FAIL;
        case RESPONSE_CORRUPTED:      return SCORE_CORRUPTED;
        case RESPONSE_NORMAL:         return SCORE_NO_CHANGE;
        case RESPONSE_TIMEOUT:
        default:                      return SCORE_RESET;
    }
}

static response_t execute_glitch(const individual_t *ind, uint32_t attempt_id) {
    glitch_command_t cmd;
    glitch_result_t result;
    while (uart_is_readable(UART_ID)) {
        uart_getc(UART_ID);
    }
    cmd.delay_cycles = ind->delay_cycles;
    cmd.fine_phase = ind->fine_phase;
    cmd.pulse_width = ind->pulse_width;
    cmd.attempt_id = attempt_id;
    queue_add_blocking(&cmd_queue, &cmd);
    while (!queue_try_remove(&result_queue, &result)) {
        tight_loop_contents();
    }
    return classify_uart_response();
}

static void record_glitch(uint32_t generation, uint32_t attempt_id,
                          const individual_t *ind, response_t response) {
    if (glitch_map_count >= GLITCH_MAP_SIZE) return;
    
    glitch_record_t *rec = &glitch_map[glitch_map_count++];
    rec->generation = generation;
    rec->attempt_id = attempt_id;
    rec->delay_cycles = ind->delay_cycles;
    rec->fine_phase = ind->fine_phase;
    rec->pulse_width = ind->pulse_width;
    rec->fitness = ind->fitness;
    rec->response = response;
}

static void output_glitch_map_csv(void) {
    printf("\n\n=== GLITCH MAP (CSV) ===\n");
    printf("generation,attempt_id,delay_cycles,fine_phase,pulse_width,fitness,response\n");
    
    for (uint32_t i = 0; i < glitch_map_count; i++) {
        glitch_record_t *rec = &glitch_map[i];
        const char *resp_str;
        switch (rec->response) {
            case RESPONSE_SUCCESS:        resp_str = "SUCCESS"; break;
            case RESPONSE_PARTIAL:        resp_str = "PARTIAL"; break;
            case RESPONSE_HEARTBEAT_FAIL: resp_str = "HEARTBEAT_FAIL"; break;
            case RESPONSE_CORRUPTED:      resp_str = "CORRUPTED"; break;
            case RESPONSE_NORMAL:         resp_str = "NORMAL"; break;
            default:                      resp_str = "TIMEOUT"; break;
        }
        printf("%lu,%lu,%lu,%lu,%lu,%ld,%s\n",
               rec->generation, rec->attempt_id,
               rec->delay_cycles, rec->fine_phase, rec->pulse_width,
               rec->fitness, resp_str);
    }
    printf("=== END GLITCH MAP ===\n\n");
}

static void init_individual(individual_t *ind) {
    ind->delay_cycles = rng_range(DELAY_CYCLES_MIN, DELAY_CYCLES_MAX);
    ind->fine_phase = rng_range(FINE_PHASE_MIN, FINE_PHASE_MAX);
    ind->pulse_width = rng_range(PULSE_WIDTH_MIN, PULSE_WIDTH_MAX);
    ind->fitness = -1;
    ind->evaluation_count = 0;
}

static void init_population(individual_t *pop, size_t size) {
    size_t grid_count = size / 4;
    for (size_t i = 0; i < grid_count && i < size; i++) {
        pop[i].delay_cycles = DELAY_CYCLES_MIN + 
            (i * (DELAY_CYCLES_MAX - DELAY_CYCLES_MIN)) / grid_count;
        pop[i].fine_phase = (i * FINE_PHASE_MAX) / grid_count;
        pop[i].pulse_width = PULSE_WIDTH_MIN + 
            (i * (PULSE_WIDTH_MAX - PULSE_WIDTH_MIN)) / grid_count;
        pop[i].fitness = -1;
        pop[i].evaluation_count = 0;
    }
    for (size_t i = grid_count; i < size; i++) {
        init_individual(&pop[i]);
    }
}

static size_t tournament_select(const individual_t *pop, size_t size) {
    size_t best_idx = rng32() % size;
    int32_t best_fit = pop[best_idx].fitness;
    
    for (size_t i = 1; i < TOURNAMENT_SIZE; i++) {
        size_t idx = rng32() % size;
        if (pop[idx].fitness > best_fit) {
            best_idx = idx;
            best_fit = pop[idx].fitness;
        }
    }
    
    return best_idx;
}

static void crossover(const individual_t *p1, const individual_t *p2,
                      individual_t *child) {
    if (rng_float() < CROSSOVER_RATE) {
        float alpha = rng_float();
        child->delay_cycles = clamp_u32(
            (int32_t)(alpha * p1->delay_cycles + (1 - alpha) * p2->delay_cycles),
            DELAY_CYCLES_MIN, DELAY_CYCLES_MAX);
        child->fine_phase = clamp_u32(
            (int32_t)(alpha * p1->fine_phase + (1 - alpha) * p2->fine_phase),
            FINE_PHASE_MIN, FINE_PHASE_MAX);
        child->pulse_width = clamp_u32(
            (int32_t)(alpha * p1->pulse_width + (1 - alpha) * p2->pulse_width),
            PULSE_WIDTH_MIN, PULSE_WIDTH_MAX);
    } else {
        const individual_t *better = (p1->fitness >= p2->fitness) ? p1 : p2;
        child->delay_cycles = better->delay_cycles;
        child->fine_phase = better->fine_phase;
        child->pulse_width = better->pulse_width;
    }
    child->fitness = -1;
    child->evaluation_count = 0;
}

static void mutate_adaptive(individual_t *ind, int32_t best_fitness, 
                            bool exploitation_mode) {
    float mutation_rate = BASE_MUTATION_RATE;
    int32_t delay_radius, phase_radius, width_radius;
    if (exploitation_mode) {
        mutation_rate *= ADAPTIVE_MUTATION_BOOST;
        delay_radius = EXPLOITATION_RADIUS;
        phase_radius = 4;
        width_radius = 2;
    } else {
        delay_radius = (DELAY_CYCLES_MAX - DELAY_CYCLES_MIN) / 8;
        phase_radius = FINE_PHASE_MAX / 2;
        width_radius = (PULSE_WIDTH_MAX - PULSE_WIDTH_MIN) / 4;
    }
    if (rng_float() < mutation_rate) {
        ind->delay_cycles = clamp_u32(
            (int32_t)ind->delay_cycles + rng_delta(delay_radius),
            DELAY_CYCLES_MIN, DELAY_CYCLES_MAX);
    }
    if (rng_float() < mutation_rate * 1.5f) {
        ind->fine_phase = clamp_u32(
            (int32_t)ind->fine_phase + rng_delta(phase_radius),
            FINE_PHASE_MIN, FINE_PHASE_MAX);
    }
    if (rng_float() < mutation_rate) {
        ind->pulse_width = clamp_u32(
            (int32_t)ind->pulse_width + rng_delta(width_radius),
            PULSE_WIDTH_MIN, PULSE_WIDTH_MAX);
    }
}

static void sort_population(individual_t *pop, size_t size) {
    for (size_t i = 1; i < size; i++) {
        individual_t key = pop[i];
        size_t j = i;
        while (j > 0 && pop[j - 1].fitness < key.fitness) {
            pop[j] = pop[j - 1];
            j--;
        }
        pop[j] = key;
    }
}

static bool should_exploit(int32_t best_fitness) {
    return best_fitness >= SCORE_PARTIAL;
}

static void run_genetic_algorithm(void) {
    individual_t population[POPULATION_SIZE];
    individual_t offspring[POPULATION_SIZE];
    uint32_t attempt_counter = 0;
    uint32_t stagnation = 0;
    int32_t prev_best_fitness = -1;
    bool exploitation_mode = false;
    init_population(population, POPULATION_SIZE);
    
    printf("[GA] Starting with population=%d, max_gen=%d\n", 
           POPULATION_SIZE, MAX_GENERATIONS);
    printf("[GA] Delay range: %d-%d cycles (%dns-%dus)\n",
           DELAY_CYCLES_MIN, DELAY_CYCLES_MAX,
           DELAY_CYCLES_MIN * 8, (DELAY_CYCLES_MAX * 8) / 1000);
    printf("[GA] Pulse width range: %d-%d cycles (%dns-%dns)\n",
           PULSE_WIDTH_MIN, PULSE_WIDTH_MAX,
           PULSE_WIDTH_MIN * 8, PULSE_WIDTH_MAX * 8);
    
    for (uint32_t gen = 0; gen < MAX_GENERATIONS && !exploit_found; gen++) {
        for (size_t i = 0; i < POPULATION_SIZE && !exploit_found; i++) {
            response_t response = execute_glitch(&population[i], attempt_counter);
            population[i].fitness = score_response(response);
            population[i].evaluation_count++;
            record_glitch(gen, attempt_counter, &population[i], response);
            attempt_counter++;
            if (response == RESPONSE_SUCCESS) {
                exploit_found = true;
                printf("\n");
                printf("*****************************************************\n");
                printf("*               EXPLOIT SUCCESSFUL!                 *\n");
                printf("*****************************************************\n");
                printf("Generation: %lu, Attempt: %lu\n", gen, attempt_counter);
                printf("Parameters:\n");
                printf("  Delay:       %lu cycles (%lu ns)\n", 
                       population[i].delay_cycles,
                       population[i].delay_cycles * 8);
                printf("  Fine Phase:  %lu cycles\n", population[i].fine_phase);
                printf("  Pulse Width: %lu cycles (%lu ns)\n",
                       population[i].pulse_width,
                       population[i].pulse_width * 8);
                printf("*****************************************************\n");
                critical_section_enter_blocking(&best_lock);
                best_ever = population[i];
                critical_section_exit(&best_lock);
                output_glitch_map_csv();
                return;
            }
            if (population[i].fitness > best_ever.fitness) {
                critical_section_enter_blocking(&best_lock);
                best_ever = population[i];
                critical_section_exit(&best_lock);
            }
            gpio_put(LED_PIN, population[i].fitness >= SCORE_PARTIAL);
        }
        sort_population(population, POPULATION_SIZE);
        if (!exploitation_mode && should_exploit(population[0].fitness)) {
            exploitation_mode = true;
            printf("[GA] Entering EXPLOITATION mode - narrowing search\n");
        }
        printf("[Gen %3lu] best=%3ld (d=%lu,p=%lu,w=%lu) | avg=%.1f | mode=%s | stag=%lu\n",
               gen, population[0].fitness,
               population[0].delay_cycles, population[0].fine_phase,
               population[0].pulse_width,
               0.0f,
               exploitation_mode ? "EXPLOIT" : "EXPLORE",
               stagnation);
        if (population[0].fitness > prev_best_fitness) {
            prev_best_fitness = population[0].fitness;
            stagnation = 0;
        } else {
            stagnation++;
        }
        if (stagnation >= STAGNATION_LIMIT) {
            printf("[GA] Stagnation detected - reseeding population\n");
            for (size_t i = ELITE_COUNT; i < POPULATION_SIZE / 2; i++) {
                init_individual(&population[i]);
            }
            for (size_t i = POPULATION_SIZE / 2; i < POPULATION_SIZE; i++) {
                population[i] = population[0];
                mutate_adaptive(&population[i], population[0].fitness, false);
            }
            stagnation = 0;
            exploitation_mode = false;
        }
        for (size_t i = 0; i < ELITE_COUNT; i++) {
            offspring[i] = population[i];
        }
        for (size_t i = ELITE_COUNT; i < POPULATION_SIZE; i++) {
            size_t p1_idx = tournament_select(population, POPULATION_SIZE);
            size_t p2_idx = tournament_select(population, POPULATION_SIZE);
            
            crossover(&population[p1_idx], &population[p2_idx], &offspring[i]);
            mutate_adaptive(&offspring[i], population[0].fitness, exploitation_mode);
        }
        memcpy(population, offspring, sizeof(population));
    }
    printf("\n[GA] Search completed - no full exploit found\n");
    printf("[GA] Best result: fitness=%ld\n", best_ever.fitness);
    printf("  Delay:       %lu cycles (%lu ns)\n", 
           best_ever.delay_cycles, best_ever.delay_cycles * 8);
    printf("  Fine Phase:  %lu cycles\n", best_ever.fine_phase);
    printf("  Pulse Width: %lu cycles (%lu ns)\n",
           best_ever.pulse_width, best_ever.pulse_width * 8);
    
    output_glitch_map_csv();
}

int main(void) {
    stdio_init_all();
    sleep_ms(2000);
    
    printf("\n");
    printf("=============================================================\n");
    printf("  HIGH-PRECISION VOLTAGE GLITCHING FRAMEWORK\n");
    printf("  RP2040 Dual-Core Architecture | PIO-Driven Glitch Engine\n");
    printf("=============================================================\n");
    printf("System Clock: %lu MHz\n", clock_get_hz(clk_sys) / 1000000);
    printf("Cycle Time:   %.1f ns\n", 1e9f / clock_get_hz(clk_sys));
    printf("Glitch Pin:   GPIO%d\n", GLITCH_PIN);
    printf("Trigger Pin:  GPIO%d\n", TRIGGER_PIN);
    printf("=============================================================\n\n");
    rng_state = (uint32_t)time_us_64() ^ 0xDEADBEEF;
    critical_section_init(&best_lock);
    queue_init(&cmd_queue, sizeof(glitch_command_t), 4);
    queue_init(&result_queue, sizeof(glitch_result_t), 4);
    gpio_init(LED_PIN);
    gpio_set_dir(LED_PIN, GPIO_OUT);
    gpio_put(LED_PIN, 0);
    uart_init(UART_ID, BAUD_RATE);
    gpio_set_function(UART_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(UART_RX_PIN, GPIO_FUNC_UART);
    uart_set_fifo_enabled(UART_ID, true);
    glitch_pio = pio0;
    pio_offset = pio_add_program(glitch_pio, &glitcher_program);
    glitch_sm = pio_claim_unused_sm(glitch_pio, true);
    glitcher_program_init(glitch_pio, glitch_sm, pio_offset, GLITCH_PIN, TRIGGER_PIN);
    printf("[INIT] PIO glitcher loaded at offset %d, SM %d\n", pio_offset, glitch_sm);
    printf("[INIT] Starting Core 0 glitch driver...\n");
    multicore_launch_core1(core0_glitch_driver);
    while (!core0_ready) {
        tight_loop_contents();
    }
    printf("[INIT] Core 0 ready - interrupts disabled, bus priority set\n");
    printf("[INIT] Core 1 running GA intelligence layer\n\n");
    run_genetic_algorithm();
    while (true) {
        gpio_put(LED_PIN, 1);
        sleep_ms(100);
        gpio_put(LED_PIN, 0);
        sleep_ms(100);
    }
    
    return 0;
}
