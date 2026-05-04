#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#define BITS_TO_TEST 1000
#define MAX_RUNS 16
#define FLUSH_CALIBRATION_SAMPLES 2000
#define L3_CALIBRATION_SAMPLES 160
#define CACHE_LINE 64
#define DEFAULT_CYCLES_PER_HALF_BIT 2000000ULL
#define DEFAULT_L3_CYCLES_PER_HALF_BIT 4000000ULL
#define DEFAULT_CLFLUSH_SAMPLES_PER_HALF 7
#define DEFAULT_L3_SAMPLES_PER_HALF 3
#define DEFAULT_L3_PROBE_KB 64
#define DEFAULT_L3_EVICT_MB 64
#define DEFAULT_L3_CHUNK_KB 1024
#define START_DELAY_CYCLES 1000000000ULL
#define DEBUG_BITS 64
#define DEFAULT_TX_CORE 0
#define DEFAULT_RX_CORE 1
#define DEFAULT_PAYLOAD_REPEAT 5
#define MAX_PAYLOAD_BYTES (BITS_TO_TEST / 8)

typedef enum {
    CHANNEL_CLFLUSH = 0,
    CHANNEL_L3 = 1,
} channel_mode_t;

typedef struct {
    channel_mode_t channel;
    uint64_t half_cycles;
    int samples_per_half;
    int tx_core;
    int rx_core;
    int runs;
    int tx_enabled;
    size_t l3_probe_bytes;
    size_t l3_evict_bytes;
    size_t l3_chunk_bytes;
    const char *csv_path;
    const char *input_file;
    uint8_t payload[MAX_PAYLOAD_BYTES];
    size_t payload_len;
    int payload_repeat;
} config_t;

typedef struct {
    volatile uint8_t *target;
    volatile uint8_t *probe_buf;
    volatile uint8_t *evict_buf;
    size_t probe_bytes;
    size_t evict_bytes;
} channel_ctx_t;

typedef struct {
    volatile uint64_t start_tsc;
    volatile int rx_ready;
    uint8_t ground_truth[BITS_TO_TEST];
    int8_t rx_bits[BITS_TO_TEST];
    uint64_t low_median[MAX_RUNS];
    uint64_t high_median[MAX_RUNS];
    uint64_t threshold[MAX_RUNS];
    int invalid_symbols[MAX_RUNS];
    double ber_results[MAX_RUNS];
} test_harness_t;

static volatile uint8_t load_sink;

static inline uint64_t rdtsc_ordered(void) {
    unsigned aux;
    _mm_lfence();
    uint64_t t = __rdtscp(&aux);
    _mm_lfence();
    return t;
}

static inline void wait_until(uint64_t tsc) {
    while (__rdtsc() < tsc) {
        _mm_pause();
    }
}

static inline void flush_line(volatile uint8_t *target) {
    _mm_clflush((const void *)target);
    _mm_mfence();
}

static inline uint64_t timed_load(volatile uint8_t *target) {
    uint64_t t0 = rdtsc_ordered();
    load_sink ^= *target;
    return rdtsc_ordered() - t0;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static uint64_t median_u64(uint64_t *values, size_t n) {
    qsort(values, n, sizeof(values[0]), cmp_u64);
    return values[n / 2];
}

static int env_is_set(const char *name) {
    char *value = getenv(name);
    return value && *value;
}

static uint64_t read_u64_env(const char *name, uint64_t fallback) {
    char *value = getenv(name);
    if (!value || !*value) {
        return fallback;
    }

    errno = 0;
    char *end = NULL;
    uint64_t parsed = strtoull(value, &end, 10);
    if (errno || end == value || *end != '\0' || (parsed == 0 && fallback != 0)) {
        fprintf(stderr, "[WARN] Ignorando %s=%s; usando %lu\n", name, value, fallback);
        return fallback;
    }
    return parsed;
}

static int read_int_env(const char *name, int fallback, int max_value) {
    uint64_t parsed = read_u64_env(name, (uint64_t)fallback);
    if (parsed > (uint64_t)max_value) {
        fprintf(stderr, "[WARN] Limitando %s a %d\n", name, max_value);
        parsed = (uint64_t)max_value;
    }
    return (int)parsed;
}

static int read_odd_int_env(const char *name, int fallback, int max_value) {
    int parsed = read_int_env(name, fallback, max_value);
    if ((parsed % 2) == 0) {
        parsed++;
    }
    return parsed;
}

static int read_bool_env(const char *name, int fallback) {
    char *value = getenv(name);
    if (!value || !*value) {
        return fallback;
    }
    return strcmp(value, "0") != 0 && strcasecmp(value, "false") != 0 && strcasecmp(value, "off") != 0;
}

static channel_mode_t read_channel_env(void) {
    char *value = getenv("PH87_CHANNEL");
    if (!value || !*value || strcasecmp(value, "clflush") == 0 || strcasecmp(value, "flush") == 0) {
        return CHANNEL_CLFLUSH;
    }
    if (strcasecmp(value, "l3") == 0 || strcasecmp(value, "prime") == 0 ||
        strcasecmp(value, "primeprobe") == 0 || strcasecmp(value, "prime+probe") == 0) {
        return CHANNEL_L3;
    }

    fprintf(stderr, "[WARN] PH87_CHANNEL=%s no reconocido; usando clflush\n", value);
    return CHANNEL_CLFLUSH;
}

static const char *channel_name(channel_mode_t channel) {
    return channel == CHANNEL_L3 ? "l3-prime-probe" : "clflush";
}

static int pin_cpu(int core) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
        fprintf(stderr, "[WARN] sched_setaffinity(core=%d): %s\n", core, strerror(errno));
        return -1;
    }
    return 0;
}

static void generate_balanced_bits(uint8_t *bits) {
    for (int i = 0; i < BITS_TO_TEST; i++) {
        bits[i] = (uint8_t)(i & 1);
    }

    for (int i = BITS_TO_TEST - 1; i > 0; i--) {
        int j = rand() % (i + 1);
        uint8_t tmp = bits[i];
        bits[i] = bits[j];
        bits[j] = tmp;
    }
}

static int load_payload_file(config_t *cfg) {
    if (!cfg->input_file || !*cfg->input_file) {
        return 0;
    }

    FILE *fp = fopen(cfg->input_file, "rb");
    if (!fp) {
        fprintf(stderr, "[ERROR] No se pudo abrir PH87_INPUT_FILE=%s: %s\n",
                cfg->input_file, strerror(errno));
        return -1;
    }

    cfg->payload_len = fread(cfg->payload, 1, sizeof(cfg->payload), fp);
    if (ferror(fp)) {
        fprintf(stderr, "[ERROR] No se pudo leer PH87_INPUT_FILE=%s\n", cfg->input_file);
        fclose(fp);
        return -1;
    }
    fclose(fp);

    while (cfg->payload_len > 0 &&
           (cfg->payload[cfg->payload_len - 1] == '\n' || cfg->payload[cfg->payload_len - 1] == '\r')) {
        cfg->payload_len--;
    }

    size_t max_payload = BITS_TO_TEST / (8U * (size_t)cfg->payload_repeat);
    if (cfg->payload_len > max_payload) {
        fprintf(stderr, "[WARN] Payload truncado de %zu a %zu bytes por PH87_PAYLOAD_REPEAT=%d\n",
                cfg->payload_len, max_payload, cfg->payload_repeat);
        cfg->payload_len = max_payload;
    }

    if (cfg->payload_len == 0) {
        fprintf(stderr, "[ERROR] PH87_INPUT_FILE esta vacio: %s\n", cfg->input_file);
        return -1;
    }

    return 0;
}

static void overlay_payload_bits(test_harness_t *harness, const config_t *cfg) {
    size_t pos = 0;
    for (size_t byte = 0; byte < cfg->payload_len; byte++) {
        for (int bit = 0; bit < 8; bit++) {
            uint8_t bit_value = (uint8_t)((cfg->payload[byte] >> (7 - bit)) & 1U);
            for (int rep = 0; rep < cfg->payload_repeat; rep++) {
                harness->ground_truth[pos++] = bit_value;
            }
        }
    }
}

static void print_escaped_bytes(const uint8_t *bytes, size_t len) {
    putchar('"');
    for (size_t i = 0; i < len; i++) {
        uint8_t c = bytes[i];
        if (c == '\\' || c == '"') {
            printf("\\%c", c);
        } else if (c >= 32 && c <= 126) {
            putchar((int)c);
        } else if (c == '\n') {
            printf("\\n");
        } else if (c == '\r') {
            printf("\\r");
        } else if (c == '\t') {
            printf("\\t");
        } else {
            printf("\\x%02x", c);
        }
    }
    putchar('"');
}

static void print_payload_reconstruction(const config_t *cfg, const test_harness_t *harness,
                                         const char *label, int run) {
    if (cfg->payload_len == 0) {
        return;
    }

    uint8_t reconstructed[MAX_PAYLOAD_BYTES];
    int unknown_bits = 0;
    int byte_errors = 0;
    memset(reconstructed, 0, sizeof(reconstructed));

    for (size_t byte = 0; byte < cfg->payload_len; byte++) {
        uint8_t value = 0;
        for (int bit = 0; bit < 8; bit++) {
            size_t pos = ((byte * 8U) + (size_t)bit) * (size_t)cfg->payload_repeat;
            int ones = 0;
            int zeros = 0;
            for (int rep = 0; rep < cfg->payload_repeat; rep++) {
                int8_t rx_bit = harness->rx_bits[pos + (size_t)rep];
                if (rx_bit < 0) {
                    unknown_bits++;
                } else if (rx_bit == 1) {
                    ones++;
                } else {
                    zeros++;
                }
            }
            int rx_bit = ones > zeros ? 1 : 0;
            value = (uint8_t)((value << 1) | (uint8_t)(rx_bit & 1));
        }
        reconstructed[byte] = value;
        if (reconstructed[byte] != cfg->payload[byte]) {
            byte_errors++;
        }
    }

    printf("[PAYLOAD %s RUN %d] source=%s expected=", label, run + 1, cfg->input_file);
    print_escaped_bytes(cfg->payload, cfg->payload_len);
    printf(" reconstructed=");
    print_escaped_bytes(reconstructed, cfg->payload_len);
    printf(" byte_errors=%d/%zu unknown_bits=%d repeat=%d\n",
           byte_errors, cfg->payload_len, unknown_bits, cfg->payload_repeat);
}

static void touch_buffer(volatile uint8_t *buf, size_t bytes) {
    size_t lines = bytes / CACHE_LINE;
    size_t stride = 167;
    if (lines == 0) {
        return;
    }
    while (stride >= lines) {
        stride = (stride / 2) | 1;
    }

    size_t idx = 0;
    for (size_t i = 0; i < lines; i++) {
        load_sink ^= buf[idx * CACHE_LINE];
        idx += stride;
        if (idx >= lines) {
            idx -= lines;
        }
    }
    _mm_lfence();
}

static uint64_t timed_probe_buffer(volatile uint8_t *buf, size_t bytes) {
    uint64_t t0 = rdtsc_ordered();
    touch_buffer(buf, bytes);
    return rdtsc_ordered() - t0;
}

static void touch_evict_chunk(const config_t *cfg, channel_ctx_t *ctx, size_t *offset) {
    size_t chunk = cfg->l3_chunk_bytes;
    if (chunk == 0 || chunk > ctx->evict_bytes) {
        chunk = ctx->evict_bytes;
    }
    if (*offset + chunk > ctx->evict_bytes) {
        *offset = 0;
    }

    touch_buffer(ctx->evict_buf + *offset, chunk);
    *offset += chunk;
    if (*offset >= ctx->evict_bytes) {
        *offset = 0;
    }
}

static uint64_t calibrate_flush_threshold(volatile uint8_t *target, uint64_t *low_med, uint64_t *high_med) {
    uint64_t cached[FLUSH_CALIBRATION_SAMPLES];
    uint64_t flushed[FLUSH_CALIBRATION_SAMPLES];

    for (int i = 0; i < FLUSH_CALIBRATION_SAMPLES; i++) {
        load_sink ^= *target;
        cached[i] = timed_load(target);

        flush_line(target);
        flushed[i] = timed_load(target);
    }

    *low_med = median_u64(cached, FLUSH_CALIBRATION_SAMPLES);
    *high_med = median_u64(flushed, FLUSH_CALIBRATION_SAMPLES);
    return *low_med + ((*high_med > *low_med) ? ((*high_med - *low_med) / 2) : 40);
}

static uint64_t calibrate_l3_threshold(channel_ctx_t *ctx, uint64_t *low_med, uint64_t *high_med) {
    uint64_t idle[L3_CALIBRATION_SAMPLES];
    uint64_t evicted[L3_CALIBRATION_SAMPLES];

    for (int i = 0; i < L3_CALIBRATION_SAMPLES; i++) {
        touch_buffer(ctx->probe_buf, ctx->probe_bytes);
        idle[i] = timed_probe_buffer(ctx->probe_buf, ctx->probe_bytes);

        touch_buffer(ctx->probe_buf, ctx->probe_bytes);
        touch_buffer(ctx->evict_buf, ctx->evict_bytes);
        evicted[i] = timed_probe_buffer(ctx->probe_buf, ctx->probe_bytes);
    }

    *low_med = median_u64(idle, L3_CALIBRATION_SAMPLES);
    *high_med = median_u64(evicted, L3_CALIBRATION_SAMPLES);
    return *low_med + ((*high_med > *low_med) ? ((*high_med - *low_med) / 2) : (*low_med / 3));
}

static uint64_t calibrate_threshold(const config_t *cfg, channel_ctx_t *ctx,
                                    uint64_t *low_med, uint64_t *high_med) {
    if (cfg->channel == CHANNEL_L3) {
        return calibrate_l3_threshold(ctx, low_med, high_med);
    }
    return calibrate_flush_threshold(ctx->target, low_med, high_med);
}

static void tx_drive_half(const config_t *cfg, channel_ctx_t *ctx, uint64_t half_start, int active) {
    uint64_t half_end = half_start + cfg->half_cycles;
    wait_until(half_start);

    size_t evict_offset = 0;
    while (__rdtsc() < half_end) {
        if (active) {
            if (cfg->channel == CHANNEL_L3) {
                touch_evict_chunk(cfg, ctx, &evict_offset);
            } else {
                flush_line(ctx->target);
            }
        }
        _mm_pause();
    }
}

static void tx_manchester(const config_t *cfg, test_harness_t *harness, channel_ctx_t *ctx) {
    for (int i = 0; i < BITS_TO_TEST; i++) {
        uint64_t slot = harness->start_tsc + ((uint64_t)i * 2ULL * cfg->half_cycles);
        int bit = harness->ground_truth[i];

        tx_drive_half(cfg, ctx, slot, bit == 1);
        tx_drive_half(cfg, ctx, slot + cfg->half_cycles, bit == 0);
    }
}

static int rx_sample_flush(const config_t *cfg, channel_ctx_t *ctx, uint64_t half_start, uint64_t threshold) {
    wait_until(half_start);
    load_sink ^= *ctx->target;
    _mm_lfence();

    int active_votes = 0;
    for (int sample = 0; sample < cfg->samples_per_half; sample++) {
        uint64_t offset = ((uint64_t)(sample + 1) * cfg->half_cycles) / (uint64_t)(cfg->samples_per_half + 1);
        wait_until(half_start + offset);
        if (timed_load(ctx->target) > threshold) {
            active_votes++;
        }
    }

    return active_votes > (cfg->samples_per_half / 2);
}

static int rx_sample_l3(const config_t *cfg, channel_ctx_t *ctx, uint64_t half_start, uint64_t threshold) {
    wait_until(half_start);
    touch_buffer(ctx->probe_buf, ctx->probe_bytes);

    int active_votes = 0;
    for (int sample = 0; sample < cfg->samples_per_half; sample++) {
        uint64_t offset = ((uint64_t)(sample + 1) * cfg->half_cycles) / (uint64_t)(cfg->samples_per_half + 1);
        wait_until(half_start + offset);
        if (timed_probe_buffer(ctx->probe_buf, ctx->probe_bytes) > threshold) {
            active_votes++;
        }
    }

    return active_votes > (cfg->samples_per_half / 2);
}

static int rx_sample_half(const config_t *cfg, channel_ctx_t *ctx, uint64_t half_start, uint64_t threshold) {
    if (cfg->channel == CHANNEL_L3) {
        return rx_sample_l3(cfg, ctx, half_start, threshold);
    }
    return rx_sample_flush(cfg, ctx, half_start, threshold);
}

static uint64_t rx_score_l3_half(const config_t *cfg, channel_ctx_t *ctx, uint64_t half_start) {
    wait_until(half_start);
    touch_buffer(ctx->probe_buf, ctx->probe_bytes);

    uint64_t score = 0;
    for (int sample = 0; sample < cfg->samples_per_half; sample++) {
        uint64_t offset = ((uint64_t)(sample + 1) * cfg->half_cycles) / (uint64_t)(cfg->samples_per_half + 1);
        wait_until(half_start + offset);
        score += timed_probe_buffer(ctx->probe_buf, ctx->probe_bytes);
    }

    return score;
}

static void rx_manchester(const config_t *cfg, test_harness_t *harness, int run_id, channel_ctx_t *ctx) {
    uint64_t low_med = 0;
    uint64_t high_med = 0;
    uint64_t threshold = calibrate_threshold(cfg, ctx, &low_med, &high_med);

    harness->low_median[run_id] = low_med;
    harness->high_median[run_id] = high_med;
    harness->threshold[run_id] = threshold;
    harness->rx_ready = 1;

    while (harness->start_tsc == 0) {
        _mm_pause();
    }

    int errors = 0;
    int invalid = 0;
    for (int i = 0; i < BITS_TO_TEST; i++) {
        uint64_t slot = harness->start_tsc + ((uint64_t)i * 2ULL * cfg->half_cycles);
        int rx_bit = 0;
        int valid = 1;

        if (cfg->channel == CHANNEL_L3) {
            uint64_t score1 = rx_score_l3_half(cfg, ctx, slot);
            uint64_t score2 = rx_score_l3_half(cfg, ctx, slot + cfg->half_cycles);
            uint64_t delta = score1 > score2 ? score1 - score2 : score2 - score1;
            uint64_t margin = high_med > low_med ? (high_med - low_med) / 6 : 0;

            rx_bit = score1 > score2 ? 1 : 0;
            if (delta < margin) {
                valid = 0;
                invalid++;
            }
        } else {
            int s1 = rx_sample_half(cfg, ctx, slot, threshold);
            int s2 = rx_sample_half(cfg, ctx, slot + cfg->half_cycles, threshold);

            if (s1 == 1 && s2 == 0) {
                rx_bit = 1;
            } else if (s1 == 0 && s2 == 1) {
                rx_bit = 0;
            } else {
                valid = 0;
                invalid++;
            }
        }

        harness->rx_bits[i] = valid ? (int8_t)rx_bit : -1;
        if (rx_bit != harness->ground_truth[i]) {
            errors++;
        }
    }

    harness->invalid_symbols[run_id] = invalid;
    harness->ber_results[run_id] = ((double)errors / BITS_TO_TEST) * 100.0;
}

static void print_bits(const char *label, const int8_t *bits, int count) {
    printf("%s", label);
    for (int i = 0; i < count; i++) {
        int bit = bits[i];
        printf("%c", bit == 0 ? '0' : bit == 1 ? '1' : 'x');
    }
    printf("\n");
}

static void print_truth(const char *label, const uint8_t *bits, int count) {
    printf("%s", label);
    for (int i = 0; i < count; i++) {
        printf("%d", bits[i]);
    }
    printf("\n");
}

static void summarize_results(const config_t *cfg, const test_harness_t *harness, const char *label) {
    double mean = 0.0;
    double sum = 0.0;
    double sd = 0.0;
    for (int i = 0; i < cfg->runs; i++) {
        sum += harness->ber_results[i];
    }

    mean = sum / cfg->runs;
    for (int i = 0; i < cfg->runs; i++) {
        double delta = harness->ber_results[i] - mean;
        sd += delta * delta;
    }
    sd = sqrt(sd / cfg->runs);

    printf("[%s] BER Medio: %.2f%% | Desviacion Estandar: %.2f\n", label, mean, sd);
}

static double mean_ber(const config_t *cfg, const test_harness_t *harness) {
    double sum = 0.0;
    for (int i = 0; i < cfg->runs; i++) {
        sum += harness->ber_results[i];
    }
    return sum / cfg->runs;
}

static void append_csv_row(const config_t *cfg, const char *label, int run,
                           uint64_t low, uint64_t high, uint64_t threshold,
                           int invalid, double ber) {
    if (!cfg->csv_path || !*cfg->csv_path) {
        return;
    }

    int new_file = access(cfg->csv_path, F_OK) != 0;
    FILE *fp = fopen(cfg->csv_path, "a");
    if (!fp) {
        fprintf(stderr, "[WARN] No se pudo escribir CSV %s: %s\n", cfg->csv_path, strerror(errno));
        return;
    }

    if (new_file) {
        fprintf(fp, "label,run,channel,tx_enabled,tx_core,rx_core,bits,half_cycles,samples_per_half,"
                    "l3_probe_kib,l3_evict_mib,l3_chunk_kib,low_median,high_median,threshold,"
                    "invalid_symbols,ber_percent\n");
    }

    fprintf(fp, "%s,%d,%s,%d,%d,%d,%d,%lu,%d,%zu,%zu,%zu,%lu,%lu,%lu,%d,%.4f\n",
            label, run + 1, channel_name(cfg->channel), cfg->tx_enabled, cfg->tx_core, cfg->rx_core,
            BITS_TO_TEST, cfg->half_cycles, cfg->samples_per_half, cfg->l3_probe_bytes / 1024,
            cfg->l3_evict_bytes / (1024 * 1024), cfg->l3_chunk_bytes / 1024, low, high,
            threshold, invalid, ber);
    fclose(fp);
}

static int run_experiment(const config_t *cfg, test_harness_t *harness, channel_ctx_t *ctx,
                          const char *label, int verbose) {
    printf("\n[%s] channel=%s tx=%s runs=%d bits=%d half_cycles=%lu samples=%d tx_core=%d rx_core=%d\n",
           label, channel_name(cfg->channel), cfg->tx_enabled ? "ON" : "OFF", cfg->runs,
           BITS_TO_TEST, cfg->half_cycles, cfg->samples_per_half, cfg->tx_core, cfg->rx_core);
    if (cfg->channel == CHANNEL_L3) {
        printf("[%s] l3_probe=%zu KiB l3_evict=%zu MiB\n", label,
               cfg->l3_probe_bytes / 1024, cfg->l3_evict_bytes / (1024 * 1024));
        printf("[%s] l3_chunk=%zu KiB\n", label, cfg->l3_chunk_bytes / 1024);
    }
    fflush(stdout);

    for (int run = 0; run < cfg->runs; run++) {
        harness->start_tsc = 0;
        harness->rx_ready = 0;
        memset(harness->rx_bits, -1, sizeof(harness->rx_bits));

        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return -1;
        }

        if (pid == 0) {
            pin_cpu(cfg->rx_core);
            rx_manchester(cfg, harness, run, ctx);
            _exit(0);
        }

        pin_cpu(cfg->tx_core);
        while (!harness->rx_ready) {
            _mm_pause();
        }

        harness->start_tsc = __rdtsc() + START_DELAY_CYCLES;
        if (cfg->tx_enabled) {
            tx_manchester(cfg, harness, ctx);
        } else {
            uint64_t end = harness->start_tsc + ((uint64_t)BITS_TO_TEST * 2ULL * cfg->half_cycles);
            wait_until(end);
        }

        int status = 0;
        if (waitpid(pid, &status, 0) < 0) {
            perror("waitpid");
            return -1;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "[ERROR] RX termino con status=0x%x\n", status);
            return -1;
        }

        printf("[%s RUN %d] calib: low=%lu high=%lu thr=%lu invalid=%d/%d BER=%.2f%%\n",
               label, run + 1, harness->low_median[run], harness->high_median[run],
               harness->threshold[run], harness->invalid_symbols[run], BITS_TO_TEST,
               harness->ber_results[run]);
        append_csv_row(cfg, label, run, harness->low_median[run], harness->high_median[run],
                       harness->threshold[run], harness->invalid_symbols[run],
                       harness->ber_results[run]);
        print_payload_reconstruction(cfg, harness, label, run);
        if (verbose) {
            print_truth("[RUN TX] ", harness->ground_truth, DEBUG_BITS);
            print_bits("[RUN RX] ", harness->rx_bits, DEBUG_BITS);
        }
    }

    summarize_results(cfg, harness, label);
    return 0;
}

static pid_t *start_load_workers(int count, int cpu_count, int tx_core, int rx_core) {
    if (count <= 0) {
        return NULL;
    }

    pid_t *pids = calloc((size_t)count, sizeof(pid_t));
    if (!pids) {
        perror("calloc load workers");
        return NULL;
    }

    for (int i = 0; i < count; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork load worker");
            break;
        }
        if (pid == 0) {
            int core = (i + 2) % cpu_count;
            if (core == tx_core || core == rx_core) {
                core = (core + 1) % cpu_count;
            }
            pin_cpu(core);
            volatile uint64_t x = (uint64_t)getpid();
            for (;;) {
                x = (x * 2862933555777941757ULL) + 3037000493ULL;
                _mm_pause();
            }
        }
        pids[i] = pid;
    }

    printf("[LOAD] workers=%d activos\n", count);
    return pids;
}

static void stop_load_workers(pid_t *pids, int count) {
    if (!pids) {
        return;
    }
    for (int i = 0; i < count; i++) {
        if (pids[i] > 0) {
            kill(pids[i], SIGTERM);
        }
    }
    for (int i = 0; i < count; i++) {
        if (pids[i] > 0) {
            waitpid(pids[i], NULL, 0);
        }
    }
    free(pids);
}

static int alloc_channel_ctx(const config_t *cfg, channel_ctx_t *ctx) {
    memset(ctx, 0, sizeof(*ctx));

    ctx->target = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (ctx->target == MAP_FAILED) {
        perror("mmap target");
        return -1;
    }
    *ctx->target = 1;

    if (cfg->channel == CHANNEL_L3) {
        ctx->probe_bytes = cfg->l3_probe_bytes;
        ctx->evict_bytes = cfg->l3_evict_bytes;

        ctx->probe_buf = mmap(NULL, ctx->probe_bytes, PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (ctx->probe_buf == MAP_FAILED) {
            perror("mmap l3 probe");
            return -1;
        }

        ctx->evict_buf = mmap(NULL, ctx->evict_bytes, PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (ctx->evict_buf == MAP_FAILED) {
            perror("mmap l3 evict");
            return -1;
        }

        memset((void *)ctx->probe_buf, 1, ctx->probe_bytes);
        memset((void *)ctx->evict_buf, 2, ctx->evict_bytes);
    }

    return 0;
}

static config_t read_config(void) {
    config_t cfg;
    memset(&cfg, 0, sizeof(cfg));

    cfg.channel = read_channel_env();
    uint64_t default_half_cycles = cfg.channel == CHANNEL_L3 ?
        DEFAULT_L3_CYCLES_PER_HALF_BIT : DEFAULT_CYCLES_PER_HALF_BIT;
    cfg.half_cycles = read_u64_env("PH87_HALF_CYCLES", default_half_cycles);
    cfg.tx_core = read_int_env("PH87_TX_CORE", DEFAULT_TX_CORE, 255);
    cfg.rx_core = read_int_env("PH87_RX_CORE", DEFAULT_RX_CORE, 255);
    cfg.runs = read_int_env("PH87_RUNS", 3, MAX_RUNS);
    cfg.tx_enabled = !read_bool_env("PH87_TX_OFF", 0);
    cfg.l3_probe_bytes = (size_t)read_u64_env("PH87_L3_PROBE_KB", DEFAULT_L3_PROBE_KB) * 1024ULL;
    cfg.l3_evict_bytes = (size_t)read_u64_env("PH87_L3_EVICT_MB", DEFAULT_L3_EVICT_MB) * 1024ULL * 1024ULL;
    cfg.l3_chunk_bytes = (size_t)read_u64_env("PH87_L3_CHUNK_KB", DEFAULT_L3_CHUNK_KB) * 1024ULL;
    cfg.csv_path = getenv("PH87_CSV");
    cfg.input_file = getenv("PH87_INPUT_FILE");
    cfg.payload_repeat = read_odd_int_env("PH87_PAYLOAD_REPEAT", DEFAULT_PAYLOAD_REPEAT, 15);

    int default_samples = cfg.channel == CHANNEL_L3 ? DEFAULT_L3_SAMPLES_PER_HALF : DEFAULT_CLFLUSH_SAMPLES_PER_HALF;
    cfg.samples_per_half = read_odd_int_env("PH87_SAMPLES_PER_HALF", default_samples, 31);

    return cfg;
}

static int run_validation(config_t cfg, test_harness_t *harness, channel_ctx_t *ctx, int verbose) {
    config_t off_cfg = cfg;
    off_cfg.tx_enabled = 0;
    if (run_experiment(&off_cfg, harness, ctx, "TX_OFF_BASELINE", verbose) != 0) {
        return -1;
    }
    double off_mean = mean_ber(&off_cfg, harness);

    config_t on_cfg = cfg;
    on_cfg.tx_enabled = 1;
    if (run_experiment(&on_cfg, harness, ctx, "TX_ON_SIGNAL", verbose) != 0) {
        return -1;
    }
    double on_mean = mean_ber(&on_cfg, harness);

    int baseline_ok = off_mean >= 45.0 && off_mean <= 55.0;
    const char *signal = on_mean <= 2.0 ? "FUERTE" : on_mean <= 5.0 ? "UTIL" : on_mean <= 20.0 ? "DEBIL" : "NO CONFIABLE";
    printf("\n[ASSESSMENT] baseline_off=%s off_ber=%.2f%% on_ber=%.2f%% signal=%s\n",
           baseline_ok ? "OK" : "REVISAR", off_mean, on_mean, signal);

    return 0;
}

static int run_core_sweep(config_t cfg, test_harness_t *harness, channel_ctx_t *ctx, int cpu_count) {
    int original_runs = cfg.runs;
    if (!env_is_set("PH87_RUNS")) {
        cfg.runs = 1;
    }
    cfg.tx_enabled = 1;

    printf("\n[SWEEP] tx_core=%d rx_core=all runs_por_par=%d canal=%s\n",
           cfg.tx_core, cfg.runs, channel_name(cfg.channel));
    for (int rx = 0; rx < cpu_count; rx++) {
        if (rx == cfg.tx_core) {
            continue;
        }
        cfg.rx_core = rx;
        char label[64];
        snprintf(label, sizeof(label), "SWEEP_TX%d_RX%d", cfg.tx_core, rx);
        if (run_experiment(&cfg, harness, ctx, label, 0) != 0) {
            cfg.runs = original_runs;
            return -1;
        }
    }

    cfg.runs = original_runs;
    return 0;
}

int main(void) {
    config_t cfg = read_config();
    int verbose = read_bool_env("PH87_VERBOSE_BITS", 1);
    int validate = read_bool_env("PH87_VALIDATE", 0);
    int sweep_cores = read_bool_env("PH87_SWEEP_CORES", 0);
    int load_workers = read_int_env("PH87_LOAD_WORKERS", 0, 128);
    int cpu_count = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (cpu_count <= 0) {
        cpu_count = 1;
    }

    srand((unsigned)time(NULL));
    if (load_payload_file(&cfg) != 0) {
        return 1;
    }

    test_harness_t *harness = mmap(NULL, sizeof(test_harness_t), PROT_READ | PROT_WRITE,
                                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (harness == MAP_FAILED) {
        perror("mmap harness");
        return 1;
    }
    generate_balanced_bits(harness->ground_truth);
    overlay_payload_bits(harness, &cfg);

    channel_ctx_t ctx;
    if (alloc_channel_ctx(&cfg, &ctx) != 0) {
        return 1;
    }

    printf("[PH-87] cache covert-channel research harness\n");
    printf("[PH-87] channel=%s cpu_count=%d validate=%d sweep=%d load_workers=%d\n",
           channel_name(cfg.channel), cpu_count, validate, sweep_cores, load_workers);
    if (cfg.csv_path && *cfg.csv_path) {
        printf("[PH-87] csv=%s\n", cfg.csv_path);
    }
    if (cfg.payload_len > 0) {
        printf("[PH-87] payload_file=%s payload_bytes=%zu payload_repeat=%d max_payload_bytes=%zu\n",
               cfg.input_file, cfg.payload_len, cfg.payload_repeat,
               BITS_TO_TEST / (8U * (size_t)cfg.payload_repeat));
    }
    fflush(stdout);

    pid_t *load_pids = start_load_workers(load_workers, cpu_count, cfg.tx_core, cfg.rx_core);

    int rc = 0;
    if (validate) {
        rc = run_validation(cfg, harness, &ctx, verbose);
    } else if (sweep_cores) {
        rc = run_core_sweep(cfg, harness, &ctx, cpu_count);
    } else {
        rc = run_experiment(&cfg, harness, &ctx, cfg.tx_enabled ? "TX_ON_SIGNAL" : "TX_OFF_BASELINE", verbose);
    }

    stop_load_workers(load_pids, load_workers);
    return rc == 0 ? 0 : 1;
}
