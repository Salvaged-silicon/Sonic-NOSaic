/* Hardware-free smoke test for libsai.so, run by CI.
 *
 * test/main.c needs the real chip. This one checks what syncd relies on
 * before it ever touches hardware: the library loads with all its symbols
 * resolved, sai_api_initialize works, every API we implement hands back a
 * method table, every other API says NOT_IMPLEMENTED (syncd queries all of
 * them at start), and the version query answers.
 *
 * When sai_entry.c gains an API, add it to IMPLEMENTED below.
 */
#include "sai.h"
#include <stdio.h>
#include <string.h>

static const sai_api_t IMPLEMENTED[] = {
    SAI_API_SWITCH, SAI_API_PORT, SAI_API_VLAN, SAI_API_FDB, SAI_API_BRIDGE,
    SAI_API_VIRTUAL_ROUTER, SAI_API_ROUTER_INTERFACE, SAI_API_NEIGHBOR,
    SAI_API_NEXT_HOP, SAI_API_NEXT_HOP_GROUP, SAI_API_ROUTE, SAI_API_HOSTIF,
    SAI_API_STP, SAI_API_LAG, SAI_API_POLICER, SAI_API_ACL, SAI_API_QUEUE,
    SAI_API_SCHEDULER_GROUP, SAI_API_SCHEDULER, SAI_API_WRED,
    SAI_API_QOS_MAP, SAI_API_BUFFER,
};

static int failures;

static void fail(const char *fmt, int a, int b)
{
    printf("FAIL: ");
    printf(fmt, a, b);
    printf("\n");
    failures++;
}

static const char *profile_get_value(sai_switch_profile_id_t id, const char *var)
{
    (void)id; (void)var;
    return NULL;
}

static int profile_get_next_value(sai_switch_profile_id_t id,
                                  const char **var, const char **value)
{
    (void)id; (void)var; (void)value;
    return -1;
}

static int is_implemented(sai_api_t api)
{
    for (size_t i = 0; i < sizeof(IMPLEMENTED) / sizeof(IMPLEMENTED[0]); i++)
        if (IMPLEMENTED[i] == api)
            return 1;
    return 0;
}

int main(void)
{
    sai_service_method_table_t services = {
        .profile_get_value = profile_get_value,
        .profile_get_next_value = profile_get_next_value,
    };
    sai_status_t st;

    if ((st = sai_api_initialize(0, &services)) != SAI_STATUS_SUCCESS)
        fail("sai_api_initialize returned %d%.0d", st, 0);

    int implemented = 0;
    for (int api = SAI_API_UNSPECIFIED + 1; api < SAI_API_MAX; api++) {
        void *table = NULL;
        st = sai_api_query((sai_api_t)api, &table);
        if (is_implemented((sai_api_t)api)) {
            /* A method table is a struct of function pointers; the first
             * is always the object's create (or equivalent) entry. */
            if (st != SAI_STATUS_SUCCESS || table == NULL || *(void **)table == NULL)
                fail("API %d: status %d, no usable method table", api, st);
            else
                implemented++;
        } else if (st != SAI_STATUS_NOT_IMPLEMENTED) {
            fail("API %d: expected NOT_IMPLEMENTED, got %d", api, st);
        }
    }
    if (implemented != (int)(sizeof(IMPLEMENTED) / sizeof(IMPLEMENTED[0])))
        fail("%d of %d implemented APIs answered", implemented,
             (int)(sizeof(IMPLEMENTED) / sizeof(IMPLEMENTED[0])));

    sai_api_version_t version = 0;
    if ((st = sai_query_api_version(&version)) != SAI_STATUS_SUCCESS || version == 0)
        fail("sai_query_api_version: status %d, version %d", st, (int)version);

    if ((st = sai_api_uninitialize()) != SAI_STATUS_SUCCESS)
        fail("sai_api_uninitialize returned %d%.0d", st, 0);

    printf("%d APIs implemented, SAI API version %llu\n", implemented,
           (unsigned long long)version);
    printf("SMOKE-RESULT: %s\n", failures ? "FAILED" : "OK");
    return failures ? 1 : 0;
}
