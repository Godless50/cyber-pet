/*
 * Simulated steering plant: brushed DC motor + gearbox + potentiometer with two end stops.
 * Position is expressed directly in ADC counts. Deterministic (own PRNG for noise).
 */
#ifndef CP_SIM_PLANT_H
#define CP_SIM_PLANT_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float pos;               /* ADC counts */
    float vel;               /* counts per second */
    float lo_stop, hi_stop;  /* end stops in ADC counts */
    float max_speed;         /* counts/s at duty 1000 (after friction) */
    float tau_s;             /* mechanical time constant */
    float friction_duty;     /* duty below which the motor does not turn */
    int polarity;            /* +1: positive duty increases ADC */
    bool motor_disconnected; /* duty has no effect */
    bool jammed;             /* shaft cannot move */
    bool wire_broken;        /* ADC reads broken_value */
    uint16_t broken_value;
    bool no_stops;           /* continuous rotation (pot wraps) */
    bool no_lo_stop;         /* the lower stop is missing (pot wraps downwards only) */
    bool same_direction;     /* faulty: any non-zero duty moves the ADC up */
    float noise;             /* +- counts of uniform noise */
    uint32_t rng;
} sim_plant_t;

void sim_plant_init(sim_plant_t *p, float start, float lo_stop, float hi_stop, int polarity);
void sim_plant_step(sim_plant_t *p, float dt_s, int16_t duty_permille);
uint16_t sim_plant_adc(sim_plant_t *p);
/* Sets the uniform ADC noise amplitude (+- counts) and reseeds the noise generator. */
void sim_plant_set_noise(sim_plant_t *p, float amplitude_counts, uint32_t seed);

#endif
