#include "sk_espos.h"

#include <stdint.h>

#include "board.h"

#include "espos_sk.h"

static esp_err_t put_register(const char *path, sk_put_handler_t cb, void *arg)
{
    return espos_sk_put_handler_register(path, cb, arg);
}

// espOS hands its callbacks an update struct; the bridge wants the value.
// Room for every input on both trees.
static struct {
    sk_value_handler_t cb;
    void *arg;
} s_subs[2 * BOARD_CHANNELS];
static size_t s_n_subs;

static void on_update(const espos_sk_update_t *u, void *arg)
{
    const size_t i = (uintptr_t)arg;
    if (u && u->value_json) {
        s_subs[i].cb(u->value_json, s_subs[i].arg);
    }
}

static esp_err_t subscribe(const char *path, sk_value_handler_t cb, void *arg)
{
    if (s_n_subs >= sizeof(s_subs) / sizeof(s_subs[0])) {
        return ESP_ERR_NO_MEM;
    }
    const size_t i = s_n_subs++;
    s_subs[i].cb = cb;
    s_subs[i].arg = arg;
    return espos_sk_subscribe(path, 0, on_update, (void *)(uintptr_t)i) > 0 ? ESP_OK : ESP_ERR_NO_MEM;
}

const sk_api_t sk_espos_api = {
    .publish_number = espos_sk_publish_number,
    .publish_string = espos_sk_publish_string,
    .declare_meta = espos_sk_declare_meta,
    .put_register = put_register,
    .publish_json = espos_sk_publish_json,
    .subscribe = subscribe,
};
