/**
 * \brief TinyUSB Mass Storage (MSC) class callbacks for the single vfat LUN.
 *
 * The block device is provided at runtime by a backend (see usb_msc.h) so this
 * file carries no storage dependency. All callbacks target LUN 0; reads/writes
 * are bounds-checked inside the backend.
 */

#include "usb_badge/usb_msc.h"
#include "usb_badge/usb_cdc.h"
#include "cdc_core/EventBus.h"
#include "cdc_core/feedback_report.h"
#include "cdc_core/UsbKeepUnlocked.h"
#include "cdc_log.h"

extern "C" {
#include "tusb.h"
#include "class/msc/msc.h"
#include "class/msc/msc_device.h"
}

#include <cstring>
#include <mutex>

static const char* TAG = "USB_MSC";

// SPC-4 additional sense code: not ready to ready change, medium may have changed.
static constexpr uint8_t ASC_MEDIUM_MAY_HAVE_CHANGED = 0x28;
// SPC-4 additional sense code: medium not present.
static constexpr uint8_t ASC_MEDIUM_NOT_PRESENT = 0x3A;
// SPC-4 additional sense code and qualifier: medium removal prevented.
static constexpr uint8_t ASC_MEDIUM_REMOVAL_PREVENTED = 0x53;
static constexpr uint8_t ASCQ_MEDIUM_REMOVAL_PREVENTED = 0x02;
// PREVENT ALLOW MEDIUM REMOVAL (SBC-3): bits of the PREVENT field that
// prevent removal; 0 allows it.
static constexpr uint8_t PREVENT_FIELD_MASK = 0x03;

// Held by every callback while it uses the backend, so a detach returns only
// after the last access through the old backend has finished.
static std::mutex s_backend_lock;
static const usb_msc_backend_t* s_backend = nullptr;
// Set when a backend is attached; the next TEST UNIT READY reports the medium change.
static bool s_medium_changed = false;
// Set by a host eject (START STOP UNIT with LoEj): the LUN reports no medium
// until a backend is attached again, the host loads the medium or a new USB
// configuration starts. s_eject_generation is the configuration of the eject.
static bool s_ejected = false;
static uint32_t s_eject_generation = 0;
// Set while the host prevents medium removal (PREVENT ALLOW MEDIUM REMOVAL),
// for the USB configuration s_prevent_generation.
static bool s_removal_prevented = false;
static uint32_t s_prevent_generation = 0;

// True while the host's eject stands. Caller holds s_backend_lock.
static bool medium_ejected() {
    return s_ejected && s_eject_generation == usb_cdc_mount_generation();
}

// True while the host of this USB configuration prevents medium removal.
// Caller holds s_backend_lock.
static bool removal_prevented() {
    return s_removal_prevented && s_prevent_generation == usb_cdc_mount_generation();
}

// True when the LUN has a medium the host may access; otherwise sets the
// sense NOT READY, MEDIUM NOT PRESENT. Caller holds s_backend_lock.
static bool medium_present(uint8_t lun) {
    if (s_backend && !medium_ejected()) return true;
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, ASC_MEDIUM_NOT_PRESENT, 0x00);
    return false;
}

extern "C" void usb_msc_set_backend(const usb_msc_backend_t* backend) {
    {
        std::lock_guard<std::mutex> guard(s_backend_lock);
        s_backend = backend;
        s_medium_changed = backend != nullptr;
        s_ejected = false;
        s_removal_prevented = false;
    }
    LOG_I(TAG, "MSC backend %s", backend ? "attached" : "detached");
}

extern "C" {

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16],
                        uint8_t product_rev[4]) {
    (void)lun;
    const char vid[] = "CDCBadge";
    const char pid[] = "vFAT Storage";
    const char rev[] = "1.0";
    std::memset(vendor_id, ' ', 8);
    std::memset(product_id, ' ', 16);
    std::memset(product_rev, ' ', 4);
    std::memcpy(vendor_id, vid, std::strlen(vid) > 8 ? 8 : std::strlen(vid));
    std::memcpy(product_id, pid, std::strlen(pid) > 16 ? 16 : std::strlen(pid));
    std::memcpy(product_rev, rev, std::strlen(rev) > 4 ? 4 : std::strlen(rev));
}

bool tud_msc_test_unit_ready_cb(uint8_t lun) {
    std::lock_guard<std::mutex> guard(s_backend_lock);
    if (!medium_present(lun)) return false;
    if (s_medium_changed) {
        s_medium_changed = false;
        tud_msc_set_sense(lun, SCSI_SENSE_UNIT_ATTENTION, ASC_MEDIUM_MAY_HAVE_CHANGED, 0x00);
        return false;
    }
    return true;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t* block_count, uint16_t* block_size) {
    std::lock_guard<std::mutex> guard(s_backend_lock);
    if (!medium_present(lun)) {
        *block_count = 0;
        *block_size = 0;
        return;
    }
    const uint16_t bs = s_backend->block_size();
    *block_size = bs;
    *block_count = bs ? static_cast<uint32_t>(s_backend->total_bytes() / bs) : 0;
}

bool tud_msc_is_writable_cb(uint8_t lun) {
    (void)lun;
    std::lock_guard<std::mutex> guard(s_backend_lock);
    return s_backend != nullptr && !medium_ejected();
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void* buffer,
                          uint32_t bufsize) {
    std::lock_guard<std::mutex> guard(s_backend_lock);
    if (!medium_present(lun)) return -1;
    // A host reading the LUN takes the volume from the badge.
    if (s_backend->set_host_active) s_backend->set_host_active(true);
    if (!s_backend->read(lba, offset, buffer, bufsize)) return -1;
    return static_cast<int32_t>(bufsize);
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t* buffer,
                           uint32_t bufsize) {
    std::lock_guard<std::mutex> guard(s_backend_lock);
    if (!medium_present(lun)) return -1;
    if (s_backend->set_host_active) s_backend->set_host_active(true);
    if (!s_backend->write(lba, offset, buffer, bufsize)) return -1;
    feedback_msc_write();
    return static_cast<int32_t>(bufsize);
}

// START STOP UNIT (SBC-3): with LoEj, Start 0 ejects the medium and returns
// the volume to the badge, Start 1 loads it again. An eject while the host
// prevents medium removal fails with MEDIUM REMOVAL PREVENTED.
bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start,
                           bool load_eject) {
    (void)power_condition;
    if (!load_eject) return true;
    std::lock_guard<std::mutex> guard(s_backend_lock);
    if (start) {
        if (medium_ejected()) s_medium_changed = true;
        s_ejected = false;
        return true;
    }
    if (removal_prevented()) {
        tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, ASC_MEDIUM_REMOVAL_PREVENTED,
                          ASCQ_MEDIUM_REMOVAL_PREVENTED);
        return false;
    }
    s_ejected = true;
    s_eject_generation = usb_cdc_mount_generation();
    if (s_backend && s_backend->set_host_active) s_backend->set_host_active(false);
    LOG_I(TAG, "MSC medium ejected by the host");
    return true;
}

bool tud_msc_prevent_allow_medium_removal_cb(uint8_t lun, uint8_t prohibit_removal,
                                             uint8_t control) {
    (void)lun;
    (void)control;
    std::lock_guard<std::mutex> guard(s_backend_lock);
    s_removal_prevented = (prohibit_removal & PREVENT_FIELD_MASK) != 0;
    s_prevent_generation = usb_cdc_mount_generation();
    return true;
}

int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void* buffer,
                        uint16_t bufsize) {
    (void)buffer;
    (void)bufsize;
    (void)scsi_cmd;
    // Reject any SCSI command not handled by the class driver.
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
    return -1;
}

void tud_umount_cb(void) {
    // The host deconfigured the device: release the volume so the badge
    // regains write access and refreshes its view, and end the USB
    // keep-unlocked mode. An unplugged cable does not reach this callback;
    // UsbMscModule releases the volume once input power is lost and the bus
    // is idle.
    {
        std::lock_guard<std::mutex> guard(s_backend_lock);
        if (s_backend && s_backend->set_host_active) s_backend->set_host_active(false);
    }
    cdc::core::UsbKeepUnlocked::instance().end();
    feedback_usb_data(false);
    cdc::core::EventBus::instance().publish(cdc::core::EventType::POWER_USB_DISCONNECTED);
}

} // extern "C"
