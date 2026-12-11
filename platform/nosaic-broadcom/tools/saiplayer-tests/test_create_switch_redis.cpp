/*
 * Minimal sairedis client that replays create_switch.rec's exact sequence
 * (INIT_VIEW -> create switch -> APPLY_VIEW) through the real sai_api as
 * orchagent would, but first raises SAI_REDIS_SWITCH_ATTR_SYNC_OPERATION_
 * RESPONSE_TIMEOUT the same way orchagent/saihelper.cpp does for known-slow
 * platforms (see its MLNX_PLATFORM_SUBSTRING etc. gate) -- this platform
 * isn't in that gate yet, and this chip's ~90-150s 48-port MDIO probe in
 * bcm_attach()/bcm_init() exceeds sairedis's 60s default response timeout
 * (SAI_REDIS_DEFAULT_SYNC_OPERATION_RESPONSE_TIMEOUT, lib/sairedis.h),
 * which is exactly why saiplayer's plain create_switch.rec replay fails
 * here: not a SAI-level failure, a client-side wait timing out while the
 * real create_switch() call is still attaching the chip in the background.
 * That attribute can't be expressed in a .rec text file at all (it has no
 * sai_metadata entry, so sai_deserialize_attr_id rejects it by name) --
 * confirmed by testing a one-line .rec with it: "invalid attr id".
 */
#include "lib/ClientServerSai.h"
#include "lib/sairedis.h"
#include "syncd/MetadataLogger.h"

#include "swss/logger.h"

#include <cstdio>

using namespace sairedis;

static const char* profileGetValue(
        sai_switch_profile_id_t,
        const char*)
{
    return nullptr;
}

static int profileGetNextValue(
        sai_switch_profile_id_t,
        const char**,
        const char**)
{
    return -1;
}

int main(int, char**)
{
    swss::Logger::getInstance().setMinPrio(swss::Logger::SWSS_NOTICE);

    SWSS_LOG_ENTER();

    syncd::MetadataLogger::initialize();

    auto sai = std::make_shared<ClientServerSai>();

    sai_service_method_table_t smt = {0};
    smt.profile_get_value = &profileGetValue;
    smt.profile_get_next_value = &profileGetNextValue;

    sai_status_t status = sai->apiInitialize(0, &smt);
    printf("apiInitialize: %d\n", status);
    if (status != SAI_STATUS_SUCCESS)
    {
        return 1;
    }

    sai_object_id_t switch_id = SAI_NULL_OBJECT_ID;
    sai_attribute_t attr;

    attr.id = SAI_REDIS_SWITCH_ATTR_SYNC_OPERATION_RESPONSE_TIMEOUT;
    attr.value.u64 = 300000; /* 5 min: this chip's real attach, observed. */
    status = sai->set(SAI_OBJECT_TYPE_SWITCH, switch_id, &attr);
    printf("set response timeout: %d\n", status);

    attr.id = SAI_REDIS_SWITCH_ATTR_USE_TEMP_VIEW;
    attr.value.booldata = true;
    status = sai->set(SAI_OBJECT_TYPE_SWITCH, switch_id, &attr);
    printf("set use temp view: %d\n", status);

    attr.id = SAI_REDIS_SWITCH_ATTR_NOTIFY_SYNCD;
    attr.value.s32 = SAI_REDIS_NOTIFY_SYNCD_INIT_VIEW;
    status = sai->set(SAI_OBJECT_TYPE_SWITCH, switch_id, &attr);
    printf("notify INIT_VIEW: %d\n", status);
    if (status != SAI_STATUS_SUCCESS)
    {
        return 1;
    }

    sai_attribute_t createAttr;
    createAttr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    createAttr.value.booldata = true;

    sai_object_id_t created_switch_id = SAI_NULL_OBJECT_ID;
    status = sai->create(SAI_OBJECT_TYPE_SWITCH, &created_switch_id, 0, 1, &createAttr);
    printf("create_switch: %d switch_id=0x%lx\n", status, created_switch_id);

    /* Matches saiplayer's own SaiPlayer::performNotifySyncd exactly: the
     * notify-syncd calls always use SAI_NULL_OBJECT_ID, never the real
     * switch id -- confirmed by reading its source after an earlier version
     * of this harness reused the created switch_id here and got
     * notify APPLY_VIEW: -1 back where saiplayer's own replay succeeds. */
    attr.id = SAI_REDIS_SWITCH_ATTR_NOTIFY_SYNCD;
    attr.value.s32 = SAI_REDIS_NOTIFY_SYNCD_APPLY_VIEW;
    status = sai->set(SAI_OBJECT_TYPE_SWITCH, switch_id, &attr);
    printf("notify APPLY_VIEW: %d\n", status);

    sai->apiUninitialize();

    printf("NOSAIC-REDIS-TEST-DONE\n");

    return 0;
}
