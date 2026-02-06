# PICO GLITCHER

rp2040 voltage glitcher. dual core setup with PIO for cycle accurate glitch timing and a genetic algorithm on the other core to search delay, phase and pulse width. crowbar circuit on a GPIO drives target VCC low for a short pulse to induce faults.

what it is

- PIO state machine does trigger wait and glitch pulse so the critical path has no CPU, no interrupts
- 8 ns resolution at 125 MHz (one PIO cycle)
- core 0 runs only the PIO glitch driver (bus priority, no UART)
- core 1 runs the GA, UART feedback and CSV output
- lock free FIFO between cores
- three parameters tuned by GA: delay_cycles, fine_phase, pulse_width
- fitness from target response (timeout, normal, corrupted, partial, success)

basically this project uses a raspberry pi pico to precisely short-circuit a target devices power supply for nanoseconds at a time using a genetic algorithm to automatically find the exact moment to cause a glitch that bypasses security or changes code execution.

high level idea

```
  [core 1]                         [core 0]
       |                                |
       |  GA picks delay/phase/width    |
       |  push params to FIFO           |
       |  ----------------------------->|  PIO pulls from FIFO
       |                                |  WAIT for trigger (GPIO15)
       |                                |  delay then drive GPIO14 low
       |  read UART response            |  (crowbar = VCC to GND)
       |  score fitness, next gen       |
       |                                |

  target (e.g. Arduino) runs code, drives trigger high at interesting moment.
  glitch on VCC can cause bit flips or skip checks. GA searches for params that yield "success".
```

hardware

- pico: GPIO14 to MOSFET gate, GPIO15 from target trigger, GPIO5 UART RX from target TX, GND common
- crowbar: target VCC through MOSFET drain/source to GND when gate driven low by Pico
- 10kΩ pull down on gate optional
- target: Arduino Uno/Nano with target.ino, pin 8 as trigger, TX to Pico RX

prerequisites

- Pico SDK installed
- cmake 3.13+
- arm gcc toolchain
- Arduino IDE (for target firmware)

build and run

build

```
mkdir build && cd build
cmake ..
make -j4
```

flash pico: copy `pico_glitcher.uf2` onto Pico when in BOOTSEL. flash target: open `target.ino` in Arduino IDE and upload to Uno/Nano.

run: wire as above, connect Pico USB to PC, open serial at 115200. GA runs and prints generations and best params until success or max generations.

```
# serial output shows generations, best fitness, and winning delay/phase/width when found
```

safety and ethics

only use on hardware you own or are authorized to test. voltage glitching can damage parts. crowbar causes high current spikes. for research and learning. not for unauthorized use.

full design, timing, tuning and wiring: [technical documentation](DOCUMENTATION.md)

creds: lorush1
