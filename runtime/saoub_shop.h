#pragma once
#include <stdint.h>

typedef struct ForgeProduct {
    char id[128];
    char name[192];
    char desc[384];
    char formatted_price[64];
    char currency[32];
    double price;
    int64_t total_gem;
    int64_t free_gem;
    int64_t charge_gem;
    int64_t bonus_gem;
    int product_type;
    int limited_count;
    int priority;
    int consumable;
} ForgeProduct;

int saoub_shop_refresh_catalog(void);
int saoub_shop_count(void);
const ForgeProduct *saoub_shop_get(int idx);
void saoub_shop_balance(int64_t *out_free, int64_t *out_charge, int64_t *out_total);
int saoub_shop_buy(const char *product_id);
