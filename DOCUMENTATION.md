# pico glitcher technical documentation

in depth reference for the rp2040 voltage glitching framework. same minimal style as the readme, all technical detail in one place.

overview

- two cores. core 0 runs only the PIO glitch driver (no interrupts, no UART, bus priority). core 1 runs init, UART, genetic algorithm and CSV output.
- communication between cores is two queues (SPSC). command queue: core 1 pushes glitch_command_t. result queue: core 0 pushes glitch_result_t after each glitch.
- PIO state machine on PIO0 does trigger wait, delay countdown and glitch pulse. CPU is not in the path from trigger to glitch.
- system clock 125 MHz. one PIO cycle = 8 ns. all delay and width values are in PIO cycles.

architecture diagram

```
  core 1 (main)                    core 0 (glitch driver)
       |                                    |
       |  queue_add_blocking(cmd_queue)      |
       |  -------------------------------->  |  queue_try_remove(cmd_queue)
       |                                    |  pio_sm_put(delay+phase)
       |                                    |  pio_sm_put(pulse_width)
       |                                    |  wait PIO IRQ 0
       |                                    |  queue_add_blocking(result_queue)
       |  queue_try_remove(result_queue)    |
       |  <--------------------------------  |
       |  classify_uart_response()          |
       |  score, GA, next individual        |
```

pins and hardware

| pico pin   | function      | direction | connect to           |
|------------|---------------|-----------|----------------------|
| GPIO14     | glitch output | out       | MOSFET gate          |
| GPIO15     | trigger input | in        | target trigger (e.g. Arduino 8) |
| GPIO5      | UART RX       | in        | target TX            |
| GPIO4      | UART TX       | out       | optional             |
| GPIO25     | LED           | out       | on-board LED         |
| GND        | ground        |           | target GND           |

crowbar circuit: target VCC is fed through MOSFET drain. source to GND. gate to Pico GPIO14. when GPIO14 goes low, MOSFET conducts and pulls target VCC toward GND for the pulse duration. 10kΩ pull down on gate optional. use N channel MOSFET (e.g. 2N7000, BSS138).

target.ino pins: trigger = 8, LED = 13, noise = A0 (floating for jitter). TX to Pico RX. GND common.

PIO program (glitcher.pio)

three programs are in the file. main.c uses the first one, `glitcher` (glitcher_program, glitcher_program_init).

program glitcher (default)

- no side set. one pull for delay (x), one for width (y).
- wait 0 pin 0 then wait 1 pin 0 (trigger rising edge).
- delay_loop: jmp x-- delay_loop.
- set pins 0 (glitch active), pulse_loop: jmp y-- pulse_loop, set pins 1, irq 0.
- pin 0 = trigger (in), set pins = glitch pin (out). init sets glitch high at rest.

program glitcher_fine

- has side set. first pull = delay (x), second pull discarded (out null 32), third = width (y). allows feeding fine_phase as extra word if you change the C side.
- same wait then delay then pulse. side set used so pin toggles can be aligned to instruction boundaries. not used by current main.c.

program glitcher_fast

- side set on every instruction. pull block side 1, mov x osr side 1, etc. wait and delay keep pin high (side 1), glitch is side 0. minimal glitch high time. would need glitcher_fast_program_init and linking glitcher_fast_program in main to use.

C side helpers (in .pio c-sdk block)

- glitcher_program_init(pio, sm, offset, glitch_pin, trigger_pin). sets pin dirs, set pins, in pins, clkdiv 1.0, SM enabled, rest state pin high.
- glitcher_fast_program_init same but with sideset pin config.
- glitcher_arm_blocking(pio, sm, delay, width). put_blocking delay then width.
- glitcher_wait_done(pio). spin until IRQ 0 then clear.

core 0 glitch driver (main.c)

- __not_in_flash_func(core0_glitch_driver). save_and_disable_interrupts, bus_ctrl_hw->priority = PROC0, then loop: remove from cmd_queue, clear IRQ, put delay+phase, put width, wait IRQ, clear IRQ, push result (attempt_id, response_code = NORMAL, latency_cycles = 0). result response_code is not used by core 1 for classification; core 1 uses UART.
- core0_ready set after first __sev so main knows driver is in loop.

core 1 GA and UART

- execute_glitch(ind, attempt_id): flush UART RX, push cmd (delay_cycles, fine_phase, pulse_width, attempt_id), block on result_queue remove, then classify_uart_response().
- classify_uart_response: 25 ms deadline. read chars. single char '0'..'3' mapped to NORMAL, HEARTBEAT_FAIL, PARTIAL, SUCCESS. '!' also SUCCESS. if no data at all, TIMEOUT. if data but no recognized code, CORRUPTED.
- score_response: SUCCESS 100, PARTIAL 5, HEARTBEAT_FAIL 3, CORRUPTED 2, NORMAL 1, TIMEOUT 0.

parameters and constants (main.c)

| name                  | value   | meaning |
|-----------------------|---------|---------|
| POPULATION_SIZE       | 24      | individuals per generation |
| MAX_GENERATIONS       | 100     | stop after this many generations |
| ELITE_COUNT           | 3       | top individuals copied unchanged |
| TOURNAMENT_SIZE       | 4       | tournament selection size |
| STAGNATION_LIMIT      | 8       | generations without improvement before reseed |
| DELAY_CYCLES_MIN/MAX  | 1/8192  | PIO cycles from trigger to glitch start |
| FINE_PHASE_MIN/MAX    | 0/31    | extra delay cycles (submitted as delay+phase in one word) |
| PULSE_WIDTH_MIN/MAX   | 1/128   | PIO cycles glitch pin low |
| BASE_MUTATION_RATE    | 0.15    | probability per parameter in explore |
| ADAPTIVE_MUTATION_BOOST| 3.0     | multiply rate in exploit mode |
| CROSSOVER_RATE        | 0.7     | blend two parents; else copy better parent |
| EXPLOITATION_THRESHOLD| 5       | fitness >= this enters exploit mode |
| EXPLOITATION_RADIUS   | 16      | max delta for delay in exploit mode |

delay sent to PIO = delay_cycles + fine_phase (one 32 bit word). width = pulse_width.

genetic algorithm flow

1. init_population: first quarter grid over delay/phase/width ranges, rest random.
2. For each generation: evaluate all individuals (execute_glitch, score, record_glitch). if any RESPONSE_SUCCESS, print success, output CSV, return.
3. sort by fitness descending. if best >= SCORE_PARTIAL and not already in exploit, set exploitation_mode true.
4. log best fitness and params, mode (EXPLORE/EXPLOIT), stagnation count.
5. if stagnation >= STAGNATION_LIMIT: reseed. keep top ELITE_COUNT. refill half with new random, half with copy of best + mutation. reset stagnation and exploitation_mode.
6. build offspring: elite copied, rest from tournament_select twice, crossover, then mutate_adaptive (radius depends on exploitation_mode).
7. replace population with offspring, next generation.

tournament_select: pick TOURNAMENT_SIZE random indices, return index with highest fitness.

crossover: with CROSSOVER_RATE blend p1 and p2 with random alpha per parameter and clamp. else copy better parent.

mutate_adaptive: in exploitation mode use EXPLOITATION_RADIUS for delay, 4 for phase, 2 for width and higher mutation rate. in explore mode use 1/8 range for delay, half for phase, 1/4 for width. fine_phase gets 1.5x mutation rate.

data structures

glitch_command_t: delay_cycles, fine_phase, pulse_width, attempt_id.

glitch_result_t: attempt_id, response_code, latency_cycles (unused).

individual_t: delay_cycles, fine_phase, pulse_width, fitness, evaluation_count.

glitch_record_t: generation, attempt_id, delay_cycles, fine_phase, pulse_width, fitness, response. up to GLITCH_MAP_SIZE (512) records, printed as CSV at success or end.

response_t: RESPONSE_TIMEOUT, RESPONSE_NORMAL, RESPONSE_HEARTBEAT_FAIL, RESPONSE_PARTIAL, RESPONSE_SUCCESS, RESPONSE_CORRUPTED.

target firmware (target.ino)

- loop: reset lock bytes (0x55, 0xAA, 0xFF), read noise from A0 for jitter, apply jitter NOPs, trigger HIGH, 2 µs delay, perform_security_check(), trigger LOW, send_status().
- perform_security_check: increment heartbeat, read lock_byte_a/b/c. check a==0x55, b==0xAA, c==0xFF and (a^b)==c. if heartbeat wrong return STATUS_HEARTBEAT_FAIL. if lock invalid but heartbeat ok return STATUS_SUCCESS (glitch broke check). if lock invalid and heartbeat wrong return STATUS_PARTIAL. else STATUS_OK.
- send_status: Serial.write('0'+ status) then flush. so '0','1','2','3' for OK, HEARTBEAT_FAIL, PARTIAL, SUCCESS. on SUCCESS also prints "!!! ACCESS GRANTED !!!" and blinks LED then spins.
- lock bytes are volatile. glitch on VCC can flip bits so the equality check fails and (a^b)==c can still hold or not. goal is to get STATUS_SUCCESS (lock invalid, heartbeat valid = one byte corrupted in a useful way).

UART protocol

- baud 115200. one character per attempt from target to Pico. '0' = NORMAL, '1' = HEARTBEAT_FAIL, '2' = PARTIAL, '3' = SUCCESS. '!' treated as SUCCESS. anything else after seeing data = CORRUPTED. 25 ms timeout with no data = TIMEOUT.

timing

- trigger to glitch start = (delay_cycles + fine_phase) × 8 ns. glitch low time = pulse_width × 8 ns.
- PIO runs at system clock. no jitter from CPU once params are in FIFO. core 0 only moves data in/out and waits on IRQ.
- target: trigger high for 2 µs then security check. so glitch must land in the window where the target is reading lock bytes or doing the check. GA searches for delay/phase/width that hit that window and corrupt one check.

build system

- cmake 3.13+, Pico SDK, arm gcc. pico_sdk_import.cmake loads SDK (env PICO_SDK_PATH or FetchContent).
- project uses pico_generate_pio_header(pico_glitcher glitcher.pio). one header for all programs in that file.
- linked libs: pico_stdlib, pico_multicore, pico_sync, hardware_pio, hardware_uart, hardware_clocks, hardware_irq.
- stdio USB enabled, UART disabled for stdio (so printf goes over USB; UART is separate for target).
- Release: -O3, -ffunction-sections, -fdata-sections, -Wl,--gc-sections. Debug: -O0 -g (timing not guaranteed).
- output: pico_glitcher.uf2. flash by BOOTSEL copy.

tuning

- faster targets: reduce DELAY_CYCLES_MAX, PULSE_WIDTH_MAX; optionally increase FINE_PHASE_MAX.
- more resilient targets: increase POPULATION_SIZE, MAX_GENERATIONS; decrease EXPLOITATION_RADIUS for finer exploit search.
- faster convergence: increase ELITE_COUNT; decrease STAGNATION_LIMIT; increase CROSSOVER_RATE.
- if you never get PARTIAL: widen delay/width ranges or check wiring and trigger timing.

failure modes and limits

- no rollback. if GA stops or you power off after a glitch, target state is whatever it is.
- core 0 blocks on cmd_queue. if core 1 never pushes (e.g. UART code hung), system deadlocks.
- glitch_map is fixed 512 entries. after that new records are dropped. CSV still prints what was recorded.
- target must send exactly one character per attempt within 25 ms or Pico reports TIMEOUT/CORRUPTED.
- Debug build: -O0 can change timing; glitch success rate may differ from Release.

safety and ethics

only use on hardware you own or are authorized to test. crowbar draws high current; ensure traces and MOSFET can handle it. voltage glitching can damage devices. for research and learning. not for unauthorized use.

license and credits

MIT. see LICENSE. creds: lorush1.
