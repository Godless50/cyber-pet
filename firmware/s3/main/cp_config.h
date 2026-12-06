/* Maps the Kconfig options (menu "CyberPet S3") onto the cp_control configuration structs. */
#ifndef CP_CONFIG_H
#define CP_CONFIG_H

#include "cp_supervisor.h"

#ifdef __cplusplus
extern "C" {
#endif

void cp_config_build(cp_sup_config_t *cfg);

#ifdef __cplusplus
}
#endif

#endif
