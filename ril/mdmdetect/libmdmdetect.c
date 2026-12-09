/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#define MAX_SUPPORTED_MDM 4
#define MDM_TYPE_INTERNAL 1

struct mdm_info_raw {
    int type;
    char mdm_name[32];
    char mdm_link[32];
    char esoc_node[256];
    char pad[900 - 4 - 32 - 32 - 256];
};

struct dev_info_raw {
    int num_modems;
    int pad;
    struct mdm_info_raw mdm_list[MAX_SUPPORTED_MDM];
};

int get_system_info(struct dev_info_raw *info) {
    if (!info)
        return -1;

    memset(info, 0, sizeof(*info));
    info->num_modems = 2;
    info->mdm_list[0].type = MDM_TYPE_INTERNAL;
    strncpy(info->mdm_list[0].mdm_name, "modem", sizeof(info->mdm_list[0].mdm_name) - 1);
    info->mdm_list[1].type = MDM_TYPE_INTERNAL;
    strncpy(info->mdm_list[1].mdm_name, "modem2", sizeof(info->mdm_list[1].mdm_name) - 1);
    return 0;
}

int esoc_framework_supported(void) {
    return 0;
}

int esoc_supported(const char *name) {
    (void)name;
    return 0;
}

int get_esoc_details(void *info, const char *name) {
    (void)info;
    (void)name;
    return -1;
}

int get_subsystem_info(const char *name, void *info) {
    (void)name;
    (void)info;
    return -1;
}

int get_peripheral_state(const char *name) {
    (void)name;
    return 1;
}

int get_soc_name(char *name) {
    if (name)
        strcpy(name, "msm");
    return 0;
}

int get_soc_link(char *name) {
    (void)name;
    return -1;
}

int get_soc_extra_link_info(char *name) {
    (void)name;
    return -1;
}

int get_soc_port(char *name) {
    (void)name;
    return -1;
}

int get_soc_ramdump_path(char *name) {
    (void)name;
    return -1;
}
