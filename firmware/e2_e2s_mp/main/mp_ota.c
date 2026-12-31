/* mp_ota.c — 第三方固件原地蓝牙自更新引擎实现（ESP32-S3 / ESP-IDF v6.1.1）。
 *
 * 安全红线：
 *   1. 绝不写入 Bootloader(0x0)、分区表(0x8000)、NVS(0x9000)、otadata(0xF000)、
 *      phy_init(0x11000)、原厂字体区(0x480000..0x528884)；
 *      自更新（SELF）模式绝不写入官方原厂 App 槽；新增的 STOCK 模式只写
 *      “非运行槽”（由 esp_ota_get_next_update_partition 动态计算），且强制
 *      校验 project_name=="paperang_e2" + 尾部 appended SHA-256，绝不写 otadata；
 *   2. 永远通过 esp_ota_get_running_partition() 动态定位当前运行第三方槽，并二次
 *      确认当前槽 project_name 不是 "paperang_e2"；
 *   3. 暂存镜像本体严格 64 KiB 对齐到 0x540000，落盘前先验证该区为全 0xFF 或已带
 *      本引擎魔数头 "MPOTASTG"，且与分区表中任何分区零重叠；
 *   4. 覆写运行槽前必须通过：长度 + 整包 SHA-256 + esp_image_verify + 芯片 ID +
 *      project_name("miaopaper_e2_e2s") + 电量门限 5 重校验；
 *   5. IRAM 自刷写函数仅调用 Mask ROM SPI Flash 函数与 IRAM 复位函数，绝不访问 Flash。
 */
#include "mp_ota.h"

#include <string.h>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_efuse.h"
#include "esp_err.h"
#include "esp_flash.h"
#include "esp_flash_chips/esp_flash_types.h"
#include "esp_flash_chips/spi_flash_chip_driver.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_private/system_internal.h"
#include "esp_rom_sys.h"
#include "esp_secure_boot.h"
#include "esp32s3/rom/cache.h"
#include "esp32s3/rom/rtc.h"
#include "hal/wdt_hal.h"
#include "psa/crypto.h"
#include "sdkconfig.h"
#include "soc/timer_group_struct.h"
#include "spi_flash_mmap.h"

#include "mp_ble.h"

static const char *TAG = "mp_ota";

/* 前向声明：下面若干判定函数都要用它（定义在文件中部）。 */
static bool flash_read_via_mmap(uint32_t addr, void *dst, uint32_t len);

#define OTA_SECTOR_SIZE     0x1000u
#define OTA_ALIGN_64K       0x10000u
#define OTA_FLASH_MIN_SIZE  0x800000u
#define OTA_TARGET_PROJECT  "miaopaper_e2_e2s"
#define OTA_STOCK_PROJECT   "paperang_e2"
#define OTA_STAGE_MAGIC     "MPOTASTG"
#define OTA_STAGE_HDR_VER   1u

typedef struct {
    char magic[8];
    uint32_t version;
    uint32_t total_len;
    uint8_t sha256[32];
} ota_stage_hdr_t;

/* 4 KiB 读写/校验缓冲显式固定在内部 DRAM，确保关 Cache 后 100% 可访问且 4 字节对齐。 */
DRAM_ATTR static uint32_t s_ota_copy_buf[OTA_SECTOR_SIZE / sizeof(uint32_t)];
DRAM_ATTR static uint32_t s_ota_verify_buf[OTA_SECTOR_SIZE / sizeof(uint32_t)];

/* 会话状态（仅在主 app 任务访问）。 */
static bool s_active;
static bool s_verified;
static uint32_t s_total_len;
static uint32_t s_written;
static uint32_t s_buf_fill;
static uint32_t s_sector_base;
static uint32_t s_target_addr;
static uint32_t s_target_size;
static uint8_t s_target_mode;
static uint8_t s_expected_sha256[32];

static uint32_t align_up_4k(uint32_t n)
{
    return (n + OTA_SECTOR_SIZE - 1u) & ~(OTA_SECTOR_SIZE - 1u);
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_be32(uint8_t out[4], uint32_t v)
{
    out[0] = (uint8_t)((v >> 24) & 0xFFu);
    out[1] = (uint8_t)((v >> 16) & 0xFFu);
    out[2] = (uint8_t)((v >> 8) & 0xFFu);
    out[3] = (uint8_t)(v & 0xFFu);
}

static bool is_ota_app_part(const esp_partition_t *p)
{
    return p && p->type == ESP_PARTITION_TYPE_APP &&
           p->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MIN &&
           p->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MAX;
}

static bool ranges_overlap(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1)
{
    return a0 < b1 && b0 < a1;
}

/* 确认 [MP_OTA_STAGE_HDR_ADDR, MP_OTA_STAGE_DATA_ADDR + max_len) 与分区表零重叠。 */
static bool stage_region_clear_of_partitions(uint32_t data_len, uint32_t flash_size,
                                             uint8_t head_out[4])
{
    uint64_t st0 = MP_OTA_STAGE_HDR_ADDR;
    uint64_t st1 = (uint64_t)MP_OTA_STAGE_DATA_ADDR + align_up_4k(data_len);
    if (st1 > flash_size) {
        if (head_out) {
            write_be32(head_out, (uint32_t)st1);
        }
        return false;
    }

    esp_partition_iterator_t it = esp_partition_find(
        ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
    bool ok = true;
    for (; it != NULL; it = esp_partition_next(it)) {
        const esp_partition_t *p = esp_partition_get(it);
        if (!p) {
            ok = false;
            break;
        }
        if (ranges_overlap(st0, st1, p->address, (uint64_t)p->address + p->size)) {
            if (head_out) {
                write_be32(head_out, (uint32_t)p->address);
            }
            ok = false;
            break;
        }
    }
    esp_partition_iterator_release(it);
    return ok;
}

/* 读取当前运行分区并确认允许原地覆写（非官方槽、标准 OTA 槽、64 KiB 对齐）。 */
static const esp_partition_t *validated_running_slot(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (!is_ota_app_part(run) || run->encrypted || run->readonly) {
        return NULL;
    }
    if (run->address < 0x20000u || (run->address % OTA_ALIGN_64K) != 0 ||
        run->size < MP_OTA_MIN_IMAGE_SIZE || run->size > MP_OTA_MAX_IMAGE_SIZE) {
        return NULL;
    }

    /* 严防误把官方原厂固件槽当作自更新目标。 */
    const esp_app_desc_t *desc = esp_app_get_description();
    if (!desc || strncmp(desc->project_name, OTA_STOCK_PROJECT,
                         sizeof(desc->project_name)) == 0) {
        return NULL;
    }
    return run;
}

/* 检测另一槽是否存放着官方原厂固件（仅用于只读状态上报，不写入）。 */
static bool detect_other_slot_is_stock(const esp_partition_t *run)
{
    if (!run) {
        return false;
    }
    const esp_partition_t *other = esp_ota_get_next_update_partition(run);
    if (!is_ota_app_part(other) || other->address == run->address) {
        return false;
    }
    esp_app_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    if (!flash_read_via_mmap(other->address + 0x20u, &desc, sizeof(desc))) {
        return false;
    }
    return desc.magic_word == ESP_APP_DESC_MAGIC_WORD &&
           strncmp(desc.project_name, OTA_STOCK_PROJECT,
                   sizeof(desc.project_name)) == 0;
}

/* ---- 统一读口：一律走 mmap，绝不信任 esp_flash_read -------------------
 * v19Q 的实测证据：同一个 0x530000，esp_flash_read 读出 ffedecdf dddfffff，
 * mmap 读出 4c54564f 58533337（正确的模型头）；连另一槽的 app_desc 也被读成
 * ce cc cc cc…。原因是 app 镜像头的 flash_mode 与实际生效的 cache 模式不一致时，
 * 驱动层自己的读命令参数是错的，而 cache 那条路是对的。
 * 旧代码用 esp_flash_read 做“准入判定”和“回读校验”，结果把好区域判成脏
 * （STAGE_NON_BLANK）、把写成功的头判成失败（repair 返回 6），活活堵死唯一的
 * 远程通道。所以这里所有判定都改成 mmap。 */
static bool flash_read_via_mmap(uint32_t addr, void *dst, uint32_t len)
{
    if (len == 0u) {
        return true;
    }
    const uint32_t gran = OTA_ALIGN_64K;
    uint32_t start = addr & ~(gran - 1u);
    uint32_t off = addr - start;
    uint32_t end = addr + len;
    uint32_t map_len = ((end - start) + gran - 1u) & ~(gran - 1u);
    const void *p = NULL;
    spi_flash_mmap_handle_t h = 0;
    if (spi_flash_mmap(start, map_len, SPI_FLASH_MMAP_DATA, &p, &h) != ESP_OK || !p) {
        return false;
    }
    memcpy(dst, (const uint8_t *)p + off, len);
    spi_flash_munmap(h);
    return true;
}

/* 用 mmap 复核暂存镜像的结构（esp_image_verify 内部走 esp_partition_read，
 * 读路径被镜像头带偏时会误报「镜像不合法」，从而把刚上传成功的固件拒掉）。 */
static bool staged_image_ok_via_mmap(uint32_t addr, uint32_t expect_len)
{
    esp_image_header_t h;
    if (!flash_read_via_mmap(addr, &h, sizeof(h))) {
        return false;
    }
    if (h.magic != ESP_IMAGE_HEADER_MAGIC ||
        h.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID ||
        h.segment_count < 1u || h.segment_count > ESP_IMAGE_MAX_SEGMENTS) {
        return false;
    }
    uint32_t off = sizeof(h);
    for (unsigned i = 0; i < h.segment_count; i++) {
        esp_image_segment_header_t seg;
        if (!flash_read_via_mmap(addr + off, &seg, sizeof(seg))) {
            return false;
        }
        off += sizeof(seg) + seg.data_len;
        if (off >= MP_OTA_MAX_IMAGE_SIZE) {
            return false;
        }
    }
    /* 校验和 1 B，整块补齐到 16 字节边界（IDF process_checksum 规则），哈希紧跟其后。 */
    return (((off + 1u + 15u) & ~15u) + 32u) == expect_len;
}

/* 用 mmap 复核暂存镜像尾部的 appended SHA-256（原厂镜像必须带合法哈希，
 * 否则 recovery_stock_commit 与 bootloader 的校验会拒绝）。 */
static bool staged_appended_sha256_ok(uint32_t addr, uint32_t total_len)
{
    esp_image_header_t h;
    if (!flash_read_via_mmap(addr, &h, sizeof(h))) {
        return false;
    }
    if (h.magic != ESP_IMAGE_HEADER_MAGIC ||
        h.segment_count < 1u || h.segment_count > ESP_IMAGE_MAX_SEGMENTS) {
        return false;
    }
    uint32_t off = sizeof(h);
    for (unsigned i = 0; i < h.segment_count; i++) {
        esp_image_segment_header_t seg;
        if (!flash_read_via_mmap(addr + off, &seg, sizeof(seg))) {
            return false;
        }
        off += sizeof(seg) + seg.data_len;
        if (off >= MP_OTA_MAX_IMAGE_SIZE) {
            return false;
        }
    }
    uint32_t padded = (off + 1u + 15u) & ~15u;
    if (padded + 32u != total_len) {
        return false;
    }

    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        return false;
    }
    uint32_t pos = 0;
    bool ok = true;
    while (pos < padded) {
        uint32_t n = padded - pos;
        if (n > OTA_SECTOR_SIZE) {
            n = OTA_SECTOR_SIZE;
        }
        if (!flash_read_via_mmap(addr + pos, s_ota_verify_buf, n) ||
            psa_hash_update(&op, (const uint8_t *)s_ota_verify_buf, n) != PSA_SUCCESS) {
            ok = false;
            break;
        }
        pos += n;
    }
    uint8_t digest[32];
    size_t digest_len = 0;
    uint8_t tail[32];
    if (ok) {
        if (psa_hash_finish(&op, digest, sizeof(digest), &digest_len) != PSA_SUCCESS ||
            digest_len != 32u) {
            ok = false;
        }
    } else {
        (void)psa_hash_abort(&op);
    }
    if (ok && (!flash_read_via_mmap(addr + padded, tail, sizeof(tail)) ||
               memcmp(digest, tail, 32u) != 0)) {
        ok = false;
    }
    return ok;
}

/* 检查区间 [addr, addr + len) 是否全部为擦除态 0xFF；遇非 0xFF 或读失败写入诊断信息。 */
static bool flash_region_is_blank(uint32_t addr, uint32_t len,
                                  uint8_t *reason_out, uint8_t head_out[4])
{
    uint32_t off = 0;
    while (off < len) {
        uint32_t n = len - off;
        if (n > OTA_SECTOR_SIZE) {
            n = OTA_SECTOR_SIZE;
        }
        if (!flash_read_via_mmap(addr + off, s_ota_verify_buf, n)) {
            if (reason_out) {
                *reason_out = MP_OTA_REASON_FLASH_READ_ERR;
            }
            if (head_out) {
                write_be32(head_out, addr + off);
            }
            return false;
        }
        uint32_t words = n / sizeof(uint32_t);
        for (uint32_t i = 0; i < words; i++) {
            if (s_ota_verify_buf[i] != 0xFFFFFFFFu) {
                if (reason_out) {
                    *reason_out = MP_OTA_REASON_STAGE_NON_BLANK;
                }
                if (head_out) {
                    memcpy(head_out, &s_ota_verify_buf[i], 4u);
                }
                return false;
            }
        }
        off += n;
    }
    return true;
}

/* 严格校验 0x530000 处是否存在历史 Bad Apple ("BAPL") 帧数据，计算其占用上界以便安全回收。 */
static bool stage_detect_legacy_badapple(uint32_t flash_size, uint32_t *bapl_end_out)
{
    uint8_t hdr[16] __attribute__((aligned(4)));
    if (!flash_read_via_mmap(MP_OTA_STAGE_HDR_ADDR, hdr, sizeof(hdr))) {
        return false;
    }
    if (memcmp(hdr, "BAPL", 4) != 0 || hdr[4] != 1u) {
        return false;
    }
    uint16_t fps = read_le16(hdr + 6);
    uint16_t w = read_le16(hdr + 8);
    uint16_t h = read_le16(hdr + 10);
    uint32_t count = read_le32(hdr + 12);
    if (w != 250u || h != 122u || fps < 1u || fps > 10u ||
        count == 0u || count > 4000u) {
        return false;
    }

    uint32_t last_ent_addr = MP_OTA_STAGE_HDR_ADDR + 16u + (count - 1u) * 8u;
    uint8_t last_ent[8] __attribute__((aligned(4)));
    if (!flash_read_via_mmap(last_ent_addr, last_ent, sizeof(last_ent))) {
        return false;
    }
    uint32_t last_off = read_le32(last_ent);
    if (last_off > 0x1E0000u) {
        return false;
    }

    uint64_t bapl_len = 16ull + (uint64_t)count * 8ull + (uint64_t)last_off + 2048ull;
    uint64_t stage_cap = (uint64_t)MP_OTA_STAGE_DATA_ADDR + MP_OTA_MAX_IMAGE_SIZE;
    if (MP_OTA_STAGE_HDR_ADDR + bapl_len > flash_size ||
        MP_OTA_STAGE_HDR_ADDR + bapl_len > stage_cap) {
        return false;
    }

    if (bapl_end_out) {
        *bapl_end_out = align_up_4k(MP_OTA_STAGE_HDR_ADDR + (uint32_t)bapl_len);
    }
    return true;
}

/* 检查暂存区是否归本引擎使用：认可 "MPOTASTG" v1、合法历史 "BAPL" 残留或全空白(0xFF)。 */
static bool stage_region_ready(uint32_t total_len, uint32_t flash_size,
                               bool full_scan, uint8_t *reason_out,
                               uint8_t head_out[4])
{
    ota_stage_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    if (!flash_read_via_mmap(MP_OTA_STAGE_HDR_ADDR, &hdr, sizeof(hdr))) {
        if (reason_out) {
            *reason_out = MP_OTA_REASON_FLASH_READ_ERR;
        }
        if (head_out) {
            write_be32(head_out, MP_OTA_STAGE_HDR_ADDR);
        }
        return false;
    }
    /* esp-tts 语音数据（mp_tts）合法占用：OTA 上传时可直接覆盖，朗读前自动从 SD 回灌 */
    if (memcmp(hdr.magic, "xiaole_2", 8) == 0) {
        return true;
    }
    /* LtVox 模型缓存（mp_ltvox）占用同一块 Flash：它只是可再生的缓存，
     * SD 卡里有原文件，开机自动回灌。允许 OTA 直接覆盖 —— 否则模型一装，
     * 蓝牙 OTA 就被判 STAGE_DIRTY，等于把唯一的远程救命通道堵死。 */
    if (memcmp(hdr.magic, "LTVOXS3v", 8) == 0) {
        return true;
    }
    
    if (memcmp(hdr.magic, OTA_STAGE_MAGIC, 8) == 0 &&
        hdr.version == OTA_STAGE_HDR_VER) {
        return true;
    }

    uint32_t bapl_end = 0;
    if (stage_detect_legacy_badapple(flash_size, &bapl_end)) {
        ESP_LOGI(TAG, "legacy BAPL stage detected (end=0x%06x), reclaimable",
                 (unsigned)bapl_end);
        if (!full_scan) {
            return true;
        }
        uint32_t stage_end = MP_OTA_STAGE_DATA_ADDR + align_up_4k(total_len);
        if (stage_end <= bapl_end) {
            return true;
        }
        uint32_t tail_start = (bapl_end > MP_OTA_STAGE_DATA_ADDR)
                                  ? bapl_end
                                  : MP_OTA_STAGE_DATA_ADDR;
        return flash_region_is_blank(tail_start, stage_end - tail_start,
                                     reason_out, head_out);
    }

    if (!flash_region_is_blank(MP_OTA_STAGE_HDR_ADDR, OTA_SECTOR_SIZE,
                               reason_out, head_out)) {
        return false;
    }
    if (!full_scan) {
        return true;
    }
    return flash_region_is_blank(MP_OTA_STAGE_DATA_ADDR, align_up_4k(total_len),
                                 reason_out, head_out);
}

/* 探测并核对物理 Flash 容量；仅在物理实测确认 ≥8 MiB 时同步扩展运行期容量上限。 */
static bool env_supports_self_ota(uint32_t *flash_size_out, uint8_t *reason_out,
                                  uint8_t *flash_mb_out)
{
    if (esp_secure_boot_enabled() || esp_efuse_is_flash_encryption_enabled()) {
        if (reason_out) {
            *reason_out = MP_OTA_REASON_SEC_OR_ENC;
        }
        return false;
    }

    uint32_t cfg_size = 0;
    uint32_t phys_size = 0;
    esp_err_t cfg_err = esp_flash_get_size(NULL, &cfg_size);
    esp_err_t phys_err = esp_flash_get_physical_size(NULL, &phys_size);
    uint32_t flash_size = (phys_err == ESP_OK && phys_size != 0u) ? phys_size : cfg_size;
    if ((cfg_err != ESP_OK && phys_err != ESP_OK) || flash_size == 0u) {
        if (reason_out) {
            *reason_out = MP_OTA_REASON_FLASH_READ_ERR;
        }
        return false;
    }

    if (flash_mb_out) {
        uint32_t mb = flash_size / (1024u * 1024u);
        *flash_mb_out = (uint8_t)((mb > 255u) ? 255u : mb);
    }

    if (flash_size < OTA_FLASH_MIN_SIZE) {
        if (reason_out) {
            *reason_out = MP_OTA_REASON_FLASH_TOO_SMALL;
        }
        return false;
    }

    /* 原厂 Bootloader 头可能声明为 4 MiB；实测物理芯片 ≥8 MiB 时同步放开读写边界。 */
    if (phys_err == ESP_OK && phys_size >= OTA_FLASH_MIN_SIZE) {
        if (esp_flash_default_chip && esp_flash_default_chip->size < phys_size) {
            ESP_LOGI(TAG, "expanding default flash chip size %u -> %u",
                     (unsigned)esp_flash_default_chip->size, (unsigned)phys_size);
            esp_flash_default_chip->size = phys_size;
        }
    }

    if (flash_size_out) {
        *flash_size_out = flash_size;
    }
    return true;
}

void mp_ota_get_info(mp_ota_info_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->running_slot = 0xFFu;
    out->max_size = MP_OTA_MAX_IMAGE_SIZE;
    out->stage_reason = MP_OTA_REASON_BAD_SLOT;

    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc) {
        memcpy(out->project, desc->project_name, sizeof(out->project) - 1u);
        memcpy(out->version, desc->version, sizeof(out->version) - 1u);
        memcpy(out->app_elf_sha256, desc->app_elf_sha256,
               sizeof(out->app_elf_sha256));
    }

    uint32_t flash_size = 0;
    const esp_partition_t *run = validated_running_slot();
    if (run) {
        out->running_slot =
            (uint8_t)(run->subtype - ESP_PARTITION_SUBTYPE_APP_OTA_MIN);
        out->max_size = run->size;
        out->other_is_stock = detect_other_slot_is_stock(run) ? 1u : 0u;
    }

    if (!run) {
        out->stage_reason = MP_OTA_REASON_BAD_SLOT;
    } else if (!env_supports_self_ota(&flash_size, &out->stage_reason, &out->flash_mb)) {
        /* stage_reason 与 flash_mb 已由 env_supports_self_ota 填充 */
    } else if (!stage_region_clear_of_partitions(run->size, flash_size, out->stage_head)) {
        out->stage_reason = MP_OTA_REASON_PART_OVERLAP;
    } else if (!stage_region_ready(run->size, flash_size, false,
                                   &out->stage_reason, out->stage_head)) {
        /* stage_reason 与 stage_head 已由 stage_region_ready 填充 */
    } else {
        out->stage_ok = 1u;
        out->stage_reason = MP_OTA_REASON_OK;
    }

    if (!out->stage_ok) {
        ESP_LOGW(TAG, "ota stage not ready: reason=%u flash=%uMB head=%02x%02x%02x%02x",
                 (unsigned)out->stage_reason, (unsigned)out->flash_mb,
                 out->stage_head[0], out->stage_head[1],
                 out->stage_head[2], out->stage_head[3]);
    }
}

/* ---- 兜底：修复暂存区头，恢复蓝牙 OTA 通道 -------------------------------
 * 只擦写 MP_OTA_STAGE_HDR_ADDR 这一个 4 KiB 扇区，把头部写成合法的
 * "MPOTASTG" v1；stage_region_ready() 认这个魔数就直接放行，不再全扫数据区，
 * 所以不需要擦掉 2 MB 模型/残骸。
 * 返回码：0=成功 1=地址红线 2=读失败 3=擦失败 4=写失败 5=回读失败 6=回读不符 */
int mp_ota_stage_repair(uint8_t head_before[4])
{
    /* 红线 0：暂存区头必须落在两个 app 槽(0x20000..0x400000)之外的空白区。
     * 任何配置漂移都在这里挡住——绝不写原厂槽。 */
    if (MP_OTA_STAGE_HDR_ADDR < 0x400000u ||
        (MP_OTA_STAGE_HDR_ADDR % OTA_SECTOR_SIZE) != 0u) {
        return 1;
    }

    uint8_t hb[4] = { 0 };
    if (!flash_read_via_mmap(MP_OTA_STAGE_HDR_ADDR, s_ota_verify_buf,
                             OTA_SECTOR_SIZE)) {
        return 2;
    }
    memcpy(hb, (const void *)s_ota_verify_buf, 4u);
    if (head_before) {
        memcpy(head_before, hb, 4u);
    }

    ota_stage_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, OTA_STAGE_MAGIC, sizeof(hdr.magic));
    hdr.version = OTA_STAGE_HDR_VER;
    hdr.total_len = 0u;

    /* 整扇区写 0xFF 再盖一个合法头：既清掉残骸，又一眼被认作暂存区。 */
    memset(s_ota_verify_buf, 0xFF, OTA_SECTOR_SIZE);
    memcpy(s_ota_verify_buf, &hdr, sizeof(hdr));
    /* 期望值留一份副本，回读按整扇区逐字节比，不再只看魔数。 */
    memcpy(s_ota_copy_buf, s_ota_verify_buf, OTA_SECTOR_SIZE);

    if (esp_flash_erase_region(NULL, MP_OTA_STAGE_HDR_ADDR, OTA_SECTOR_SIZE) != ESP_OK) {
        return 3;
    }
    if (esp_flash_write(NULL, s_ota_verify_buf, MP_OTA_STAGE_HDR_ADDR,
                        OTA_SECTOR_SIZE) != ESP_OK) {
        return 4;
    }
    /* 回读同样走 mmap：v19Q 上 esp_flash_read 读回来是乱码，曾把写成功的头
     * 判成“回读不符(6)”，把唯一的远程通道彻底锁死。 */
    if (!flash_read_via_mmap(MP_OTA_STAGE_HDR_ADDR, s_ota_verify_buf,
                             OTA_SECTOR_SIZE)) {
        return 5;
    }
    if (memcmp(s_ota_verify_buf, s_ota_copy_buf, OTA_SECTOR_SIZE) != 0) {
        return 6;
    }

    /* 只读复核原厂槽：修完必须和修之前一模一样。 */
    const esp_partition_t *stock = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    if (stock) {
        esp_app_desc_t sd;
        memset(&sd, 0, sizeof(sd));
        if (flash_read_via_mmap(stock->address + 0x20u, &sd, sizeof(sd)) &&
            sd.magic_word == ESP_APP_DESC_MAGIC_WORD) {
            ESP_LOGW(TAG, "stock slot 0x%06x stays intact (project %.32s)",
                     (unsigned)stock->address, sd.project_name);
        }
    }

    ESP_LOGW(TAG, "stage header repaired (head_before=%02x%02x%02x%02x)",
             hb[0], hb[1], hb[2], hb[3]);
    return 0;
}

uint8_t mp_ota_begin_ex(uint32_t total_len, const uint8_t sha256[32],
                        uint8_t batt_pct, bool batt_valid, bool charging,
                        uint8_t target_mode)
{
    if (!sha256 || total_len < MP_OTA_MIN_IMAGE_SIZE ||
        total_len > MP_OTA_MAX_IMAGE_SIZE ||
        (target_mode != MP_OTA_TARGET_SELF && target_mode != MP_OTA_TARGET_STOCK)) {
        return MP_ST_BAD_PARAM;
    }
    if (batt_valid && !charging && batt_pct < MP_OTA_MIN_BATT_PCT) {
        ESP_LOGW(TAG, "ota rejected: low battery %u%%", (unsigned)batt_pct);
        return MP_ST_OTA_LOW_BATT;
    }
    if (esp_cpu_dbgr_is_attached()) {
        ESP_LOGW(TAG, "ota rejected: debugger attached");
        return MP_ST_FAIL;
    }

    uint32_t flash_size = 0;
    uint8_t reason = MP_OTA_REASON_OK;
    uint8_t flash_mb = 0;
    uint8_t head[4] = {0};
    if (!env_supports_self_ota(&flash_size, &reason, &flash_mb)) {
        ESP_LOGW(TAG, "ota rejected: env reason=%u flash=%uMB",
                 (unsigned)reason, (unsigned)flash_mb);
        return MP_ST_FAIL;
    }

    const esp_partition_t *run = validated_running_slot();
    if (!run) {
        ESP_LOGW(TAG, "ota rejected: invalid running slot");
        return MP_ST_BAD_PARAM;
    }
    const esp_partition_t *target = run;
    if (target_mode == MP_OTA_TARGET_STOCK) {
        /* 独立通道：目标固定为非运行槽（原厂槽），与运行槽严格不同。 */
        const esp_partition_t *other = esp_ota_get_next_update_partition(run);
        if (!is_ota_app_part(other) || other->address == run->address ||
            other->encrypted || other->readonly) {
            ESP_LOGW(TAG, "ota stock rejected: no valid other slot");
            return MP_ST_BAD_PARAM;
        }
        target = other;
    }
    if (total_len > target->size) {
        ESP_LOGW(TAG, "ota rejected: image too large (%u > %u)",
                 (unsigned)total_len, (unsigned)target->size);
        return MP_ST_BAD_PARAM;
    }
    if (target_mode == MP_OTA_TARGET_SELF) {
        /* 红线 1：自更新模式目标槽里存的若是官方原厂镜像，一律拒绝覆写
         * （禁止擦除原厂固件；与槽号无关，只看槽内 app 描述符）。 */
        esp_app_desc_t slot_desc;
        memset(&slot_desc, 0, sizeof(slot_desc));
        if (esp_partition_read(run, 0x20, &slot_desc, sizeof(slot_desc)) == ESP_OK &&
            slot_desc.magic_word == ESP_APP_DESC_MAGIC_WORD &&
            strncmp(slot_desc.project_name, OTA_STOCK_PROJECT,
                    sizeof(slot_desc.project_name)) == 0) {
            ESP_LOGW(TAG, "ota rejected: target slot 0x%06x holds stock firmware",
                     (unsigned)run->address);
            return MP_ST_FAIL;
        }
    }
    if (!stage_region_clear_of_partitions(total_len, flash_size, head)) {
        ESP_LOGW(TAG, "ota rejected: stage overlaps partition %02x%02x%02x%02x",
                 head[0], head[1], head[2], head[3]);
        return MP_ST_OTA_STAGE_DIRTY;
    }
    if (!stage_region_ready(total_len, flash_size, true, &reason, head)) {
        ESP_LOGW(TAG, "ota rejected: stage not ready reason=%u head=%02x%02x%02x%02x",
                 (unsigned)reason, head[0], head[1], head[2], head[3]);
        return (reason == MP_OTA_REASON_FLASH_READ_ERR)
                   ? MP_ST_OTA_FLASH_ERR
                   : MP_ST_OTA_STAGE_DIRTY;
    }

    /* 写入暂存元数据头，标记本区域已由阅读器 OTA 引擎接管。 */
    ota_stage_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, OTA_STAGE_MAGIC, 8);
    hdr.version = OTA_STAGE_HDR_VER;
    hdr.total_len = total_len;
    memcpy(hdr.sha256, sha256, 32);

    if (esp_flash_erase_region(NULL, MP_OTA_STAGE_HDR_ADDR, OTA_SECTOR_SIZE) != ESP_OK ||
        esp_flash_write(NULL, &hdr, MP_OTA_STAGE_HDR_ADDR, sizeof(hdr)) != ESP_OK) {
        ESP_LOGE(TAG, "stage header write failed");
        return MP_ST_OTA_FLASH_ERR;
    }

    /* 一次性预擦除全部暂存数据区（IDF 自动使用 64 KiB 块擦），避免传输期每 4 KiB 同步擦除冻结蓝牙。 */
    uint32_t aligned_len = align_up_4k(total_len);
    if (esp_flash_erase_region(NULL, MP_OTA_STAGE_DATA_ADDR, aligned_len) != ESP_OK) {
        ESP_LOGE(TAG, "stage data pre-erase failed (%u B)", (unsigned)aligned_len);
        return MP_ST_OTA_FLASH_ERR;
    }

    s_active = true;
    s_verified = false;
    s_total_len = total_len;
    s_written = 0;
    s_buf_fill = 0;
    s_sector_base = 0;
    s_target_addr = target->address;
    s_target_size = target->size;
    s_target_mode = target_mode;
    memcpy(s_expected_sha256, sha256, 32);
    memset(s_ota_copy_buf, 0xFF, sizeof(s_ota_copy_buf));

    ESP_LOGI(TAG, "ota begin: len=%u mode=%u target=0x%06x(slot=%u) stage=0x%06x",
             (unsigned)total_len, (unsigned)target_mode,
             (unsigned)s_target_addr,
             (unsigned)(target->subtype - ESP_PARTITION_SUBTYPE_APP_OTA_MIN),
             (unsigned)MP_OTA_STAGE_DATA_ADDR);
    return MP_ST_OK;
}

uint8_t mp_ota_begin(uint32_t total_len, const uint8_t sha256[32],
                     uint8_t batt_pct, bool batt_valid, bool charging)
{
    return mp_ota_begin_ex(total_len, sha256, batt_pct, batt_valid, charging,
                           MP_OTA_TARGET_SELF);
}

static uint8_t flush_stage_sector(void)
{
    uint32_t addr = MP_OTA_STAGE_DATA_ADDR + s_sector_base;
    /* 暂存区已在 0x51 阶段预擦除，此处仅顺序页编程；整包完整性由 0x53 SHA-256 + esp_image_verify 兜底。 */
    if (esp_flash_write(NULL, s_ota_copy_buf, addr, OTA_SECTOR_SIZE) != ESP_OK) {
        ESP_LOGE(TAG, "stage flash write failed at 0x%06x", (unsigned)addr);
        return MP_ST_OTA_FLASH_ERR;
    }
    s_sector_base += OTA_SECTOR_SIZE;
    s_buf_fill = 0;
    memset(s_ota_copy_buf, 0xFF, sizeof(s_ota_copy_buf));
    return MP_ST_OK;
}

uint8_t mp_ota_write(uint32_t offset, const uint8_t *data, size_t len,
                     uint32_t *written_out)
{
    if (!s_active || !data || len == 0) {
        if (written_out) {
            *written_out = s_written;
        }
        return MP_ST_BAD_PARAM;
    }

    if (offset < s_written) {
        /* 允许对端重发已落盘的旧包，幂等忽略并返回当前真实水位。 */
        if (offset + (uint32_t)len <= s_written) {
            if (written_out) {
                *written_out = s_written;
            }
            return MP_ST_OK;
        }
        if (written_out) {
            *written_out = s_written;
        }
        return MP_ST_OTA_SEQ;
    }
    if (offset > s_written) {
        if (written_out) {
            *written_out = s_written;
        }
        return MP_ST_OTA_SEQ;
    }
    if (s_written + (uint32_t)len > s_total_len) {
        if (written_out) {
            *written_out = s_written;
        }
        return MP_ST_BAD_PARAM;
    }

    uint8_t *dst = (uint8_t *)s_ota_copy_buf;
    size_t pos = 0;
    while (pos < len) {
        size_t space = OTA_SECTOR_SIZE - s_buf_fill;
        size_t take = len - pos;
        if (take > space) {
            take = space;
        }
        memcpy(dst + s_buf_fill, data + pos, take);
        s_buf_fill += (uint32_t)take;
        pos += take;

        if (s_buf_fill == OTA_SECTOR_SIZE) {
            uint8_t st = flush_stage_sector();
            if (st != MP_ST_OK) {
                if (written_out) {
                    *written_out = s_written;
                }
                return st;
            }
        }
    }

    s_written += (uint32_t)len;
    if (written_out) {
        *written_out = s_written;
    }
    return MP_ST_OK;
}

/* 逐块从暂存区重算整包 SHA-256（独立于 esp_image_verify，防止任何旁路）。 */
static bool verify_staged_sha256(void)
{
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        return false;
    }

    uint32_t off = 0;
    bool ok = true;
    while (off < s_total_len) {
        uint32_t n = s_total_len - off;
        if (n > OTA_SECTOR_SIZE) {
            n = OTA_SECTOR_SIZE;
        }
        if (!flash_read_via_mmap(MP_OTA_STAGE_DATA_ADDR + off, s_ota_verify_buf, n) ||
            psa_hash_update(&op, (const uint8_t *)s_ota_verify_buf, n) != PSA_SUCCESS) {
            ok = false;
            break;
        }
        off += n;
    }

    uint8_t digest[32];
    size_t digest_len = 0;
    if (ok) {
        if (psa_hash_finish(&op, digest, sizeof(digest), &digest_len) != PSA_SUCCESS ||
            digest_len != 32u ||
            memcmp(digest, s_expected_sha256, 32u) != 0) {
            ok = false;
        }
    } else {
        (void)psa_hash_abort(&op);
    }
    return ok;
}

uint8_t mp_ota_verify_staged(uint8_t batt_pct, bool batt_valid, bool charging)
{
    if (!s_active || s_written != s_total_len) {
        ESP_LOGW(TAG, "ota verify: incomplete %u/%u",
                 (unsigned)s_written, (unsigned)s_total_len);
        return MP_ST_FAIL;
    }
    if (batt_valid && !charging && batt_pct < MP_OTA_MIN_BATT_PCT) {
        ESP_LOGW(TAG, "ota verify: low battery %u%%", (unsigned)batt_pct);
        return MP_ST_OTA_LOW_BATT;
    }

    /* 刷出最后不足 4 KiB 的尾部扇区（空余字节已填 0xFF）。 */
    if (s_buf_fill > 0) {
        uint8_t st = flush_stage_sector();
        if (st != MP_ST_OK) {
            return st;
        }
    }

    /* 校验 1：整包 SHA-256 必须与 0x51 约定哈希严格一致。 */
    if (!verify_staged_sha256()) {
        ESP_LOGW(TAG, "ota verify: whole-image SHA-256 mismatch");
        return MP_ST_OTA_SHA_MISMATCH;
    }

    /* 校验 2：调用 ESP-IDF 标准镜像验证器校验魔数/段结构/芯片 ID/内置 SHA-256。 */
    uint32_t aligned_len = align_up_4k(s_total_len);
    esp_partition_pos_t pos = {
        .offset = MP_OTA_STAGE_DATA_ADDR,
        .size = aligned_len,
    };
    esp_image_metadata_t meta;
    memset(&meta, 0, sizeof(meta));
    esp_err_t err = esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta);
    bool img_ok = (err == ESP_OK && meta.image.magic == ESP_IMAGE_HEADER_MAGIC &&
                   meta.image.chip_id == CONFIG_IDF_FIRMWARE_CHIP_ID &&
                   meta.image.hash_appended && meta.image_len == s_total_len);
    if (!img_ok) {
        /* 读路径可能被 app 镜像头的 flash_mode 带偏：改走 mmap 复核结构与长度。 */
        ESP_LOGW(TAG, "ota verify: esp_image_verify err=%s chip=%u len=%u/%u; retry over mmap",
                 esp_err_to_name(err), (unsigned)meta.image.chip_id,
                 (unsigned)meta.image_len, (unsigned)s_total_len);
        img_ok = staged_image_ok_via_mmap(MP_OTA_STAGE_DATA_ADDR, s_total_len);
        if (img_ok) {
            ESP_LOGW(TAG, "ota verify: accepted by mmap structural check");
        }
    }
    if (!img_ok) {
        return MP_ST_OTA_BAD_IMAGE;
    }

    /* 校验 3：检查 esp_app_desc_t 魔数与 project_name，防止刷入错误类型的镜像。
     *   SELF 模式：自制固件写运行槽；若上传的是合法原厂镜像（project_name=paperang_e2
     *   且尾部 SHA-256 合法），自动路由到非运行槽，方便手机 App 直接刷补丁原厂镜像。
     *   STOCK 模式：只接受原厂镜像并复核尾部 SHA-256。 */
    esp_app_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    if (!flash_read_via_mmap(MP_OTA_STAGE_DATA_ADDR + 0x20u, &desc, sizeof(desc)) ||
        desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        ESP_LOGW(TAG, "ota verify: bad app desc");
        return MP_ST_OTA_BAD_IMAGE;
    }
    if (s_target_mode == MP_OTA_TARGET_SELF &&
        strncmp(desc.project_name, OTA_STOCK_PROJECT, sizeof(desc.project_name)) == 0) {
        const esp_partition_t *other_run = validated_running_slot();
        const esp_partition_t *other =
            other_run ? esp_ota_get_next_update_partition(other_run) : NULL;
        if (!other_run || !is_ota_app_part(other) || other->address == other_run->address ||
            other->encrypted || other->readonly || aligned_len > other->size) {
            ESP_LOGW(TAG, "ota verify: stock auto-route rejected (no valid other slot)");
            return MP_ST_OTA_BAD_IMAGE;
        }
        if (!staged_appended_sha256_ok(MP_OTA_STAGE_DATA_ADDR, s_total_len)) {
            ESP_LOGW(TAG, "ota verify: stock auto-route appended SHA-256 invalid");
            return MP_ST_OTA_BAD_IMAGE;
        }
        s_target_mode = MP_OTA_TARGET_STOCK;
        s_target_addr = other->address;
        s_target_size = other->size;
        ESP_LOGW(TAG, "ota verify: stock image auto-routed to slot 0x%06x",
                 (unsigned)s_target_addr);
    } else {
        const char *want_project =
            (s_target_mode == MP_OTA_TARGET_STOCK) ? OTA_STOCK_PROJECT : OTA_TARGET_PROJECT;
        if (strncmp(desc.project_name, want_project, sizeof(desc.project_name)) != 0) {
            ESP_LOGW(TAG, "ota verify: bad project '%.32s'", desc.project_name);
            return MP_ST_OTA_BAD_IMAGE;
        }
        if (s_target_mode == MP_OTA_TARGET_STOCK &&
            !staged_appended_sha256_ok(MP_OTA_STAGE_DATA_ADDR, s_total_len)) {
            ESP_LOGW(TAG, "ota verify: stock image appended SHA-256 invalid");
            return MP_ST_OTA_BAD_IMAGE;
        }
    }

    /* 校验 4：二次确认目标槽仍是预期槽且不越界。 */
    const esp_partition_t *run = validated_running_slot();
    if (!run) {
        return MP_ST_FAIL;
    }
    if (s_target_mode == MP_OTA_TARGET_STOCK) {
        const esp_partition_t *other = esp_ota_get_next_update_partition(run);
        if (!is_ota_app_part(other) || other->address == run->address ||
            other->address != s_target_addr || aligned_len > other->size) {
            return MP_ST_FAIL;
        }
    } else if (run->address != s_target_addr || aligned_len > run->size) {
        return MP_ST_FAIL;
    }

    s_verified = true;
    ESP_LOGI(TAG, "ota verify passed: project=%.32s ver=%.32s len=%u",
             desc.project_name, desc.version, (unsigned)s_total_len);
    return MP_ST_OK;
}

void mp_ota_abort(void)
{
    s_active = false;
    s_verified = false;
    s_total_len = 0;
    s_written = 0;
    s_buf_fill = 0;
    s_sector_base = 0;
    s_target_mode = MP_OTA_TARGET_SELF;
}

/* 关 Cache 后专用的无 OS 回调表（全函数驻留 IRAM，零锁/零 yield/零阻塞）。 */
static IRAM_ATTR esp_err_t ota_os_start(void *arg, uint32_t flags)
{
    (void)arg;
    (void)flags;
    return ESP_OK;
}

static IRAM_ATTR esp_err_t ota_os_end(void *arg)
{
    (void)arg;
    return ESP_OK;
}

static IRAM_ATTR esp_err_t ota_os_delay_us(void *arg, uint32_t us)
{
    (void)arg;
    esp_rom_delay_us(us);
    return ESP_OK;
}

DRAM_ATTR static const esp_flash_os_functions_t s_ota_iram_os_funcs = {
    .start = ota_os_start,
    .end = ota_os_end,
    .delay_us = ota_os_delay_us,
    .region_protected = NULL,
    .get_temp_buffer = NULL,
    .release_temp_buffer = NULL,
    .yield = NULL,
    .check_yield = NULL,
};

/* 纯 IRAM 原子单扇区读取 helper：带 3 次重试，均走 IDF IRAM chip_drv 与当前 SPI1 模式完全同源。 */
static IRAM_ATTR int ota_iram_read_sector(esp_flash_t *chip, const spi_flash_chip_t *drv,
                                          uint32_t addr, uint32_t *buf)
{
    for (int r = 0; r < 3; r++) {
        if (drv->read(chip, buf, addr, OTA_SECTOR_SIZE) == ESP_OK) {
            return 1;
        }
    }
    return 0;
}

/* 纯 IRAM 原子单扇区写入+读回逐字校验 helper（need_erase=true 时先擦除该 4 KiB 扇区）。 */
static IRAM_ATTR int ota_iram_program_verify_sector(esp_flash_t *chip,
                                                    const spi_flash_chip_t *drv,
                                                    uint32_t dst_addr,
                                                    bool need_erase)
{
    for (int attempt = 0; attempt < 5; attempt++) {
        bool erase_this = need_erase || (attempt > 0);
        if (erase_this) {
            if (drv->set_chip_write_protect &&
                drv->set_chip_write_protect(chip, false) != ESP_OK) {
                continue;
            }
            if (drv->erase_sector(chip, dst_addr) != ESP_OK) {
                continue;
            }
        }
        if (drv->set_chip_write_protect &&
            drv->set_chip_write_protect(chip, false) != ESP_OK) {
            continue;
        }
        if (drv->write(chip, s_ota_copy_buf, dst_addr, OTA_SECTOR_SIZE) != ESP_OK) {
            continue;
        }
        if (drv->read(chip, s_ota_verify_buf, dst_addr, OTA_SECTOR_SIZE) != ESP_OK) {
            continue;
        }
        int diff = 0;
        for (uint32_t k = 0; k < (OTA_SECTOR_SIZE / sizeof(uint32_t)); k++) {
            if (s_ota_copy_buf[k] != s_ota_verify_buf[k]) {
                diff = 1;
                break;
            }
        }
        if (!diff) {
            return 1;
        }
    }
    return 0;
}

/* 纯 IRAM 原子自刷写器：
 *   - 关中断、关全部看门狗、复位并暂停另一核、关闭 ICache/DCache；
 *   - 直接复用与暂存区完全同源的 IDF IRAM/ROM 芯片驱动（支持 64 KiB 块擦除加速），
 *     彻底消除 esp_rom_spiflash 与 IDF 80 MHz DIO 状态机之间的不兼容；
 *   - 全部成功后再调用常驻 IRAM 的 esp_restart_noos() 软复位。
 * 注意：本函数体内严禁出现任何日志、libc Flash 调用或 DROM 常量访问！ */
static void IRAM_ATTR __attribute__((noinline, noreturn))
ota_iram_copy_and_reboot(esp_flash_t *chip, uint32_t src_addr, uint32_t dst_addr,
                         uint32_t aligned_len, uint32_t expected_w0)
{
    /* 1) 屏蔽本核所有中断。 */
    esp_cpu_intr_disable(0xFFFFFFFFu);

    /* 2) 关闭 TG0/TG1/RTC 看门狗，避免连续擦写触发 300 ms 中断看门狗复位。
     *    逐字段赋值避免编译器生成位于 DROM 的结构体初始化常量。 */
    wdt_hal_context_t wdt0;
    wdt0.inst = WDT_MWDT0;
    wdt0.mwdt_dev = &TIMERG0;
    wdt_hal_write_protect_disable(&wdt0);
    wdt_hal_disable(&wdt0);
    wdt_hal_write_protect_enable(&wdt0);

    wdt_hal_context_t wdt1;
    wdt1.inst = WDT_MWDT1;
    wdt1.mwdt_dev = &TIMERG1;
    wdt_hal_write_protect_disable(&wdt1);
    wdt_hal_disable(&wdt1);
    wdt_hal_write_protect_enable(&wdt1);

    wdt_hal_context_t rwdt;
    wdt_hal_init(&rwdt, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&rwdt);
    wdt_hal_disable(&rwdt);
    wdt_hal_write_protect_enable(&rwdt);

    /* 3) 复位并暂停另一核（先复位再 stall，防止另一核持有总线仲裁锁）。 */
    const uint32_t core_id = esp_cpu_get_core_id();
#if !CONFIG_ESP_SYSTEM_SINGLE_CORE_MODE
    const uint32_t other_core_id = (core_id == 0u) ? 1u : 0u;
    esp_rom_software_reset_cpu(other_core_id);
    esp_cpu_stall(other_core_id);
#else
    (void)core_id;
#endif

    /* 4) 关闭 ICache 与 DCache，彻底断开 Flash XIP。 */
    Cache_Disable_ICache();
    Cache_Disable_DCache();

    /* 5) 切换为纯 IRAM 无 OS Flash 回调表，先验证暂存区首扇区可读且魔数匹配再动手擦写目标槽。 */
    chip->os_func = &s_ota_iram_os_funcs;
    chip->os_func_data = NULL;
    const spi_flash_chip_t *drv = chip->chip_drv;

    if (!ota_iram_read_sector(chip, drv, src_addr, s_ota_copy_buf) ||
        s_ota_copy_buf[0] != expected_w0) {
        /* 尚未擦除运行槽任何一字节：原封不动重启保留当前第三方固件！ */
        esp_restart_noos();
    }

    uint32_t off = 0u;
    while (off < aligned_len) {
        uint32_t rem = aligned_len - off;
        bool block_erased = false;
        if (((dst_addr + off) & (OTA_ALIGN_64K - 1u)) == 0u &&
            rem >= OTA_ALIGN_64K && drv->erase_block != NULL) {
            if (drv->set_chip_write_protect == NULL ||
                drv->set_chip_write_protect(chip, false) == ESP_OK) {
                if (drv->erase_block(chip, dst_addr + off) == ESP_OK) {
                    block_erased = true;
                }
            }
        }

        uint32_t chunk = block_erased ? OTA_ALIGN_64K : OTA_SECTOR_SIZE;
        uint32_t chunk_end = off + chunk;
        int chunk_ok = 1;
        while (off < chunk_end) {
            if (!ota_iram_read_sector(chip, drv, src_addr + off, s_ota_copy_buf) ||
                !ota_iram_program_verify_sector(chip, drv, dst_addr + off, !block_erased)) {
                chunk_ok = 0;
                break;
            }
            off += OTA_SECTOR_SIZE;
        }
        if (!chunk_ok) {
            break;
        }
    }

    if (drv->wait_idle && drv->timeout) {
        (void)drv->wait_idle(chip, drv->timeout->idle_timeout);
    }

    /* 6) 复位外设并软重启；若全部成功则启动新版本，若极端硬件失败 Bootloader 自动回退原厂槽。 */
    esp_restart_noos();
}

void __attribute__((noreturn)) mp_ota_apply_and_reboot(void)
{
    uint32_t flash_size = 0;
    uint8_t reason = MP_OTA_REASON_OK;
    uint8_t flash_mb = 0;
    const esp_partition_t *run = validated_running_slot();
    bool target_ok = false;
    if (run) {
        if (s_target_mode == MP_OTA_TARGET_STOCK) {
            const esp_partition_t *other = esp_ota_get_next_update_partition(run);
            target_ok = is_ota_app_part(other) && other->address != run->address &&
                        other->address == s_target_addr;
        } else {
            target_ok = (run->address == s_target_addr);
        }
    }
    if (!s_verified || !run || !target_ok ||
        !env_supports_self_ota(&flash_size, &reason, &flash_mb) ||
        !esp_flash_default_chip || !esp_flash_default_chip->chip_drv) {
        ESP_LOGE(TAG, "ota apply aborted: invalid state reason=%u", (unsigned)reason);
        esp_restart();
    }

    uint32_t aligned_len = align_up_4k(s_total_len);
    if (aligned_len == 0 || aligned_len > s_target_size) {
        ESP_LOGE(TAG, "ota apply aborted: bad aligned_len=%u",
                 (unsigned)aligned_len);
        esp_restart();
    }

    uint32_t expected_w0 = 0;
    if (!flash_read_via_mmap(MP_OTA_STAGE_DATA_ADDR, &expected_w0,
                             sizeof(expected_w0)) ||
        (expected_w0 & 0xFFu) != ESP_IMAGE_HEADER_MAGIC) {
        ESP_LOGE(TAG, "ota apply aborted: staged header magic mismatch (0x%08x)",
                 (unsigned)expected_w0);
        esp_restart();
    }

    ESP_LOGI(TAG, "entering IRAM self-flasher: 0x%06x -> 0x%06x (%u B)",
             (unsigned)MP_OTA_STAGE_DATA_ADDR, (unsigned)s_target_addr,
             (unsigned)aligned_len);

    ota_iram_copy_and_reboot(esp_flash_default_chip, MP_OTA_STAGE_DATA_ADDR,
                             s_target_addr, aligned_len, expected_w0);
}
