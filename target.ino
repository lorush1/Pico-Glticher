

#include <Arduino.h>

const int TRIGGER_PIN = 8;
const int LED_PIN = 13;
const int NOISE_PIN = A0;

const uint8_t LOCKED_PATTERN_A = 0x55;
const uint8_t LOCKED_PATTERN_B = 0xAA;
const uint8_t LOCKED_PATTERN_C = 0xFF;

volatile uint8_t lock_byte_a = LOCKED_PATTERN_A;
volatile uint8_t lock_byte_b = LOCKED_PATTERN_B;
volatile uint8_t lock_byte_c = LOCKED_PATTERN_C;

volatile uint8_t heartbeat_counter = 0;
volatile uint32_t loop_count = 0;

enum target_status_t {
    STATUS_OK             = 0,
    STATUS_HEARTBEAT_FAIL = 1,
    STATUS_PARTIAL        = 2,
    STATUS_SUCCESS        = 3,
};

uint8_t generate_jitter(void) {
    uint16_t noise = analogRead(NOISE_PIN);
    noise ^= (analogRead(NOISE_PIN) << 2);
    noise ^= (analogRead(NOISE_PIN) >> 1);
    return noise & 0x0F;
}

void apply_jitter(uint8_t cycles) {
    for (uint8_t i = 0; i < cycles; i++) {
        asm volatile("nop");
    }
}

target_status_t __attribute__((noinline)) perform_security_check(void) {
    uint8_t hb_before = heartbeat_counter;
    heartbeat_counter++;

    uint8_t a = lock_byte_a;
    uint8_t b = lock_byte_b;
    uint8_t c = lock_byte_c;

    bool check_a = (a == LOCKED_PATTERN_A);
    bool check_b = (b == LOCKED_PATTERN_B);
    bool check_c = (c == LOCKED_PATTERN_C);
    bool check_xor = ((a ^ b) == c);
    bool lock_valid = check_a && check_b && check_c && check_xor;
    bool heartbeat_valid = (heartbeat_counter == (uint8_t)(hb_before + 1));

    if (!heartbeat_valid) {
        return STATUS_HEARTBEAT_FAIL;
    }

    if (!lock_valid) {
        if (heartbeat_valid) {
            return STATUS_SUCCESS;
        }
        return STATUS_PARTIAL;
    }

    return STATUS_OK;
}

void send_status(target_status_t status) {
    Serial.write('0' + status);
    Serial.flush();
}

void reset_lock_bytes(void) {
    noInterrupts();
    lock_byte_a = LOCKED_PATTERN_A;
    lock_byte_b = LOCKED_PATTERN_B;
    lock_byte_c = LOCKED_PATTERN_C;
    interrupts();
}

void setup() {
    pinMode(TRIGGER_PIN, OUTPUT);
    pinMode(LED_PIN, OUTPUT);
    pinMode(NOISE_PIN, INPUT);
    digitalWrite(TRIGGER_PIN, LOW);
    digitalWrite(LED_PIN, LOW);
    Serial.begin(115200);
    while (!Serial) {
        ;
    }
    Serial.println(F("=== Glitch Target Online ==="));
    Serial.print(F("Lock A: 0x")); Serial.println(LOCKED_PATTERN_A, HEX);
    Serial.print(F("Lock B: 0x")); Serial.println(LOCKED_PATTERN_B, HEX);
    Serial.print(F("Lock C: 0x")); Serial.println(LOCKED_PATTERN_C, HEX);
    Serial.println(F("Waiting for glitch attempts..."));
    delay(100);
}

void loop() {
    reset_lock_bytes();
    uint8_t jitter = generate_jitter();
    apply_jitter(jitter);
    digitalWrite(TRIGGER_PIN, HIGH);
    delayMicroseconds(2);
    target_status_t status = perform_security_check();
    digitalWrite(TRIGGER_PIN, LOW);
    send_status(status);
    if (status == STATUS_SUCCESS) {
        digitalWrite(LED_PIN, HIGH);
        Serial.println(F("\r\n!!! ACCESS GRANTED !!!"));
        Serial.print(F("Exploited at loop: "));
        Serial.println(loop_count);
        while (1) {
            digitalWrite(LED_PIN, HIGH);
            delay(100);
            digitalWrite(LED_PIN, LOW);
            delay(100);
        }
    }
    if (status == STATUS_PARTIAL || status == STATUS_HEARTBEAT_FAIL) {
        digitalWrite(LED_PIN, HIGH);
        delayMicroseconds(100);
        digitalWrite(LED_PIN, LOW);
    }
    loop_count++;
    delay(10);
}