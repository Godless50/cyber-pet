#include "sim_plant.h"

void sim_plant_init(sim_plant_t *p, float start, float lo_stop, float hi_stop, int polarity)
{
    p->pos = start;
    p->vel = 0.0f;
    p->lo_stop = lo_stop;
    p->hi_stop = hi_stop;
    p->max_speed = 5000.0f;
    p->tau_s = 0.02f;
    p->friction_duty = 80.0f;
    p->polarity = polarity;
    p->motor_disconnected = false;
    p->jammed = false;
    p->wire_broken = false;
    p->broken_value = 0;
    p->no_stops = false;
    p->no_lo_stop = false;
    p->same_direction = false;
    p->noise = 2.0f;
    p->rng = 0x12345678u;
}

void sim_plant_step(sim_plant_t *p, float dt_s, int16_t duty_permille)
{
    float duty = (float)duty_permille;
    float mag = duty < 0.0f ? -duty : duty;
    float eff = 0.0f;
    if (!p->motor_disconnected && mag > p->friction_duty) {
        eff = (mag - p->friction_duty) / 1000.0f * p->max_speed;
        if (duty < 0.0f && !p->same_direction) {
            eff = -eff;
        }
        if (!p->same_direction) {
            eff *= (float)p->polarity;
        }
    }
    if (p->jammed) {
        p->vel = 0.0f;
        return;
    }
    /* First-order velocity response; friction stops the shaft quickly when unpowered. */
    p->vel += (eff - p->vel) * (dt_s / (p->tau_s + dt_s));
    p->pos += p->vel * dt_s;
    if (p->no_stops) {
        while (p->pos > 4000.0f) {
            p->pos -= 3900.0f;
        }
        while (p->pos < 100.0f) {
            p->pos += 3900.0f;
        }
        return;
    }
    if (p->no_lo_stop) {
        while (p->pos < 300.0f) {
            p->pos += 2000.0f;
        }
    }
    if (p->pos > p->hi_stop) {
        p->pos = p->hi_stop;
        p->vel = 0.0f;
    }
    if (!p->no_lo_stop && p->pos < p->lo_stop) {
        p->pos = p->lo_stop;
        p->vel = 0.0f;
    }
}

uint16_t sim_plant_adc(sim_plant_t *p)
{
    if (p->wire_broken) {
        return p->broken_value;
    }
    uint32_t x = p->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    p->rng = x;
    float n = ((float)(x % 2001u) / 1000.0f - 1.0f) * p->noise;
    float v = p->pos + n;
    if (v < 0.0f) {
        v = 0.0f;
    }
    if (v > 4095.0f) {
        v = 4095.0f;
    }
    return (uint16_t)(v + 0.5f);
}

void sim_plant_set_noise(sim_plant_t *p, float amplitude_counts, uint32_t seed)
{
    p->noise = amplitude_counts < 0.0f ? -amplitude_counts : amplitude_counts;
    p->rng = seed != 0u ? seed : 0x12345678u;
}
