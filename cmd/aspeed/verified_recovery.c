// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 */

#include <common.h>
#include <asm/unaligned.h>
#include <command.h>
#include <dfu.h>
#include <env.h>
#include <g_dnl.h>
#include <hash.h>
#include <mapmem.h>
#include <spi.h>
#include <spi_flash.h>
#include <aspeed_recovery_flash.h>
#include <u-boot/cptra_ipc.h>
#include <u-boot/crc.h>

#define RECOVERY_FIRMWARE_SIZE		0x03f30000U
#define RECOVERY_FULL_FLASH_SIZE	0x04000000U
#define RECOVERY_DEFAULT_LOAD_ADDR	0x408000000ULL
#define RECOVERY_SPI_BUS		0
#define RECOVERY_SPI_SPEED		20000000
#define RECOVERY_READBACK_CHUNK		SZ_1M
#define RECOVERY_UPDATE_BLOCK_SIZE	SZ_64K
#define RECOVERY_UPDATE_BLOCK_COUNT	1011U
#define RECOVERY_TARGET_BOTH		2
#define RECOVERY_FW_LOG_OFFSET		0x03f30000U
#define RECOVERY_FW_LOG_SIZE		0x00080000U
#define RECOVERY_DEBUG_TOKEN_OFFSET	0x03fe0000U
#define RECOVERY_DEBUG_TOKEN_SIZE	0x00008000U
#define RECOVERY_PDS_OFFSET		0x03ff8000U
#define RECOVERY_PDS_SIZE		0x00008000U

#define FLSH_MAGIC			0x48534c46U
#define FLSH_VERSION			1
#define FLSH_MAX_IMAGES			127
#define FLSH_CALIPTRA_FW_ID		0x0001U
#define FLSH_SOC_MANIFEST_ID		0x0002U
#define FLSH_FMC_MANIFEST_ID		0x4e560001U

#define CPTRA_AUTH_MANIFEST_MARKER	0x41544d4eU
#define CPTRA_IMC_ENTRY_COUNT		127
#define CPTRA_UEFI_FW_ID		0x09U
#define CPTRA_DEBUG_FW_ID		0xfffffffeU
#define CPTRA_DEBUG_MANIFEST_FW_ID	0xffffffffU
#define FW_METADATA_LOCATION_FW_ID	0xfffffffdU
#define LEGACY_FW_METADATA_LOCATION_FW_ID 0xfffffffcU

#define RECOVERY_METADATA_OFFSET	0x03f20000U
#define RECOVERY_METADATA_SIZE		SZ_4K
#define RECOVERY_FW_MANIFEST_OFFSET	(RECOVERY_METADATA_OFFSET + \
					 RECOVERY_METADATA_SIZE)
#define RECOVERY_FW_MANIFEST_MAX_SIZE	(20 * SZ_1K)
#define RECOVERY_METADATA_REVISION	0x0200U
#define RECOVERY_METADATA_HASH_OFFSET	160U
#define RECOVERY_METADATA_HASH_COUNT	8U
#define RECOVERY_FW_ID_BOOT_MANIFEST	2U
#define RECOVERY_FW_ID_ATF		3U
#define RECOVERY_FW_ID_OPTEE		4U
#define RECOVERY_FW_ID_UBOOT		5U
#define RECOVERY_FW_ID_BMC		6U
#define RECOVERY_FW_ID_METADATA		7U
#define RECOVERY_FW_ID_CERT_STORE	8U
#define RECOVERY_FW_ID_FIRST		RECOVERY_FW_ID_BOOT_MANIFEST
#define RECOVERY_FW_ID_LAST		RECOVERY_FW_ID_CERT_STORE
#define RECOVERY_IME_IGNORE_AUTH	BIT(2)
#define RECOVERY_FMLC_VERSION		1U

#define RECOVERY_RANGES_OVERLAP(_a, _as, _b, _bs) \
	((_a) < (_b) + (_bs) && (_b) < (_a) + (_as))

#define AUTHORIZE_IMAGE			0xdeadc0deU
#define AUTHORIZE_SKIP_STASH		BIT(0)
#define AUTHORIZE_SOURCE_IN_REQUEST	1

struct flsh_header {
	u32 magic;
	u16 version;
	u16 image_count;
} __packed;

struct flsh_checksums {
	u32 header_crc;
	u32 payload_crc;
} __packed;

struct flsh_image_info {
	u32 identifier;
	u32 offset;
	u32 size;
} __packed;

struct cptra_manifest_ime {
	u32 fw_id;
	u32 flags;
	u8 digest[48];
} __packed;

/*
 * The ASPEED wrapper includes SVN fields which are not part of the Caliptra
 * SET_AUTH_MANIFEST request. Keep this definition synchronized with
 * apps/mcu-runtime/src/include/manifest.h.
 */
struct aspeed_manifest_preamble {
	u32 manifest_marker;
	u32 preamble_size;
	u32 manifest_version;
	u32 manifest_sec_version;
	u32 manifest_flags;
	u32 manifest_vendor_ecc384_key[24];
	u32 manifest_vendor_lms_key[12];
	u32 manifest_vendor_ecc384_sig[24];
	u32 manifest_vendor_lms_sig[405];
	u32 manifest_owner_ecc384_key[24];
	u32 manifest_owner_lms_key[12];
	u32 manifest_owner_ecc384_sig[24];
	u32 manifest_owner_lms_sig[405];
	u32 manifest_owner_svn_ecc384_sig[24];
	u32 manifest_owner_svn_lms_sig[405];
	u32 metadata_vendor_ecc384_sig[24];
	u32 metadata_vendor_lms_sig[405];
	u32 metadata_owner_ecc384_sig[24];
	u32 metadata_owner_lms_sig[405];
} __packed;

struct aspeed_soc_manifest {
	struct aspeed_manifest_preamble preamble;
	u32 ime_count;
	struct cptra_manifest_ime ime[CPTRA_IMC_ENTRY_COUNT];
} __packed;

struct cptra_manifest_preamble {
	u32 manifest_marker;
	u32 preamble_size;
	u32 manifest_version;
	u32 manifest_flags;
	u32 manifest_vendor_ecc384_key[24];
	u32 manifest_vendor_lms_key[12];
	u32 manifest_vendor_ecc384_sig[24];
	u32 manifest_vendor_lms_sig[405];
	u32 manifest_owner_ecc384_key[24];
	u32 manifest_owner_lms_key[12];
	u32 manifest_owner_ecc384_sig[24];
	u32 manifest_owner_lms_sig[405];
	u32 metadata_vendor_ecc384_sig[24];
	u32 metadata_vendor_lms_sig[405];
	u32 metadata_owner_ecc384_sig[24];
	u32 metadata_owner_lms_sig[405];
} __packed;

struct cptra_set_auth_manifest_input {
	u32 manifest_size;
	struct cptra_manifest_preamble preamble;
	u32 metadata_entry_count;
	struct cptra_manifest_ime metadata_entries[CPTRA_IMC_ENTRY_COUNT];
} __packed;

struct cptra_set_auth_manifest_output {
	u32 checksum;
	u32 fips_status;
} __packed;

struct cptra_authorize_input {
	u8 fw_id[4];
	u8 measurement[48];
	u8 context[48];
	u32 svn;
	u32 flags;
	u32 source;
} __packed;

struct cptra_authorize_output {
	u32 checksum;
	u32 fips_status;
	u32 auth_req_result;
} __packed;

struct recovery_flsh {
	const u8 *base;
	u32 size;
	const struct flsh_header *header;
	const struct flsh_checksums *checksums;
	const struct flsh_image_info *images;
	u32 used_size;
};

struct recovery_fw_location {
	u32 metadata_offset;
	u32 metadata_size;
	u32 manifest_offset;
	u32 manifest_size;
};

struct recovery_metadata_hash {
	u32 offset;
	u32 length;
	u32 ap_info0;
	u32 ap_info1;
	u8 hash[48];
} __packed;

enum recovery_update_phase {
	RECOVERY_UPDATE_COMPARE = 0,
	RECOVERY_UPDATE_ERASE,
	RECOVERY_UPDATE_PROGRAM,
};

struct recovery_update_state {
	struct spi_flash *flash;
	const u8 *candidate;
	u8 *compare_buf;
	u32 offset;
	u32 program_offset;
	u32 saved_erasesize;
	u8 saved_erase_opcode;
	bool erase_mode_set;
	enum recovery_update_phase phase;
	const char *failure_phase;
	u8 dfu_status;
	size_t skipped;
	size_t program_without_ff_skip;
	size_t programmed;
	size_t candidate_pages;
	size_t candidate_ff_pages;
	ulong start_ms;
	ulong compare_ms;
	ulong erase_ms;
	ulong program_ms;
	ulong last_progress_ms;
};

enum recovery_phase {
	RECOVERY_PHASE_IDLE = 0,
	RECOVERY_PHASE_AUTH,
	RECOVERY_PHASE_DIGEST,
	RECOVERY_PHASE_UNLOCK,
	RECOVERY_PHASE_ERASE_STATE,
	RECOVERY_PHASE_PROGRAM,
	RECOVERY_PHASE_READBACK,
	RECOVERY_PHASE_DONE,
	RECOVERY_PHASE_FAILED,
};

struct recovery_dfu_state {
	bool active;
	bool complete;
	int chip_select;
	u64 received;

	enum recovery_phase phase;
	int cur_cs;
	const u8 *candidate;
	struct spi_flash *flashes[2];
	struct recovery_update_state *update;
	struct hash_algo *hash_algo;
	void *hash_ctx;
	u8 *readback_buf;
	u32 readback_offset;
	u8 expected_digest[48];
	u8 actual_digest[48];
	bool digest_valid;
	u8 dfu_status;
	const char *failure_phase;
	int result;
	ulong total_start;
	ulong phase_start;
	ulong last_progress_ms;
};

static struct recovery_dfu_state recovery_dfu;

static bool range_valid(u32 offset, u32 size, u32 limit)
{
	return offset <= limit && size <= limit - offset;
}

static int validate_flsh(const void *buf, u32 size, struct recovery_flsh *flsh)
{
	const struct flsh_header *header = buf;
	const struct flsh_checksums *checksums;
	const struct flsh_image_info *images;
	u32 table_end;
	u32 used_size;
	u32 i, j;

	if (size < sizeof(*header) + sizeof(*checksums))
		return -EINVAL;

	if (header->magic != FLSH_MAGIC || header->version != FLSH_VERSION) {
		printf("Recovery: unsupported FLSH header (magic %#x, version %u)\n",
		       header->magic, header->version);
		return -EINVAL;
	}

	if (!header->image_count || header->image_count > FLSH_MAX_IMAGES) {
		printf("Recovery: invalid FLSH image count %u\n",
		       header->image_count);
		return -EINVAL;
	}

	table_end = sizeof(*header) + sizeof(*checksums) +
		    header->image_count * sizeof(*images);
	if (table_end > size)
		return -EINVAL;

	checksums = (const void *)(header + 1);
	images = (const void *)(checksums + 1);
	used_size = table_end;

	if (crc32(0, (const u8 *)header, sizeof(*header)) !=
	    checksums->header_crc) {
		printf("Recovery: FLSH header CRC mismatch\n");
		return -EBADMSG;
	}

	for (i = 0; i < header->image_count; i++) {
		u32 end;

		if (images[i].offset < table_end ||
		    !range_valid(images[i].offset, images[i].size, size)) {
			printf("Recovery: FLSH image %#x is out of bounds\n",
			       images[i].identifier);
			return -EINVAL;
		}

		end = images[i].offset + images[i].size;
		if (end > used_size)
			used_size = end;

		for (j = 0; j < i; j++) {
			u32 prev_end = images[j].offset + images[j].size;

			if (images[i].identifier == images[j].identifier) {
				printf("Recovery: duplicate FLSH image %#x\n",
				       images[i].identifier);
				return -EINVAL;
			}

			if (images[i].offset < prev_end &&
			    images[j].offset < end) {
				printf("Recovery: overlapping FLSH images %#x and %#x\n",
				       images[j].identifier,
				       images[i].identifier);
				return -EINVAL;
			}
		}
	}

	if (crc32(0, (const u8 *)buf + sizeof(*header) +
		    sizeof(*checksums),
		    used_size - sizeof(*header) - sizeof(*checksums)) !=
	    checksums->payload_crc) {
		printf("Recovery: FLSH payload CRC mismatch\n");
		return -EBADMSG;
	}

	flsh->base = buf;
	flsh->size = size;
	flsh->header = header;
	flsh->checksums = checksums;
	flsh->images = images;
	flsh->used_size = used_size;

	return 0;
}

static const struct flsh_image_info *
find_flsh_image(const struct recovery_flsh *flsh, u32 identifier)
{
	u32 i;

	for (i = 0; i < flsh->header->image_count; i++)
		if (flsh->images[i].identifier == identifier)
			return &flsh->images[i];

	return NULL;
}

static bool fw_id_to_identifier(u32 fw_id, u32 *identifier)
{
	static const u32 image_ids[] = {
		FLSH_SOC_MANIFEST_ID, 0x0003,
		0x1000, 0x1001, 0x1002, 0x1003, 0x1004, 0x1005,
		0x1006, 0x1007, 0x1008, 0x1009, 0x100a, 0x100b,
		0x100c,
	};

	if (fw_id >= ARRAY_SIZE(image_ids))
		return false;

	*identifier = image_ids[fw_id];
	return true;
}

static bool identifier_to_fw_id(u32 identifier, u32 *fw_id)
{
	u32 candidate;

	for (candidate = 0; candidate <= 0x0e; candidate++) {
		u32 mapped;

		if (fw_id_to_identifier(candidate, &mapped) &&
		    mapped == identifier) {
			*fw_id = candidate;
			return true;
		}
	}

	return false;
}

static int recovery_sha384(const void *buf, u32 size, u8 digest[48])
{
	struct hash_algo *algo;
	void *ctx;
	u8 zero[4] = { 0 };
	u32 pad = ALIGN(size, 4) - size;
	int ret;

	ret = hash_progressive_lookup_algo("sha384", &algo);
	if (ret)
		return ret;

	ret = algo->hash_init(algo, &ctx);
	if (ret)
		return ret;

	ret = algo->hash_update(algo, ctx, buf, size, !pad);
	if (ret)
		return ret;

	if (pad) {
		ret = algo->hash_update(algo, ctx, zero, pad, 1);
		if (ret)
			return ret;
	}

	return algo->hash_finish(algo, ctx, digest, 48);
}

static void convert_preamble(struct cptra_manifest_preamble *dst,
			     const struct aspeed_manifest_preamble *src)
{
	dst->manifest_marker = src->manifest_marker;
	dst->preamble_size = src->preamble_size;
	dst->manifest_version = src->manifest_version;
	dst->manifest_flags = src->manifest_flags;
	memcpy(dst->manifest_vendor_ecc384_key,
	       src->manifest_vendor_ecc384_key,
	       sizeof(dst->manifest_vendor_ecc384_key));
	memcpy(dst->manifest_vendor_lms_key, src->manifest_vendor_lms_key,
	       sizeof(dst->manifest_vendor_lms_key));
	memcpy(dst->manifest_vendor_ecc384_sig,
	       src->manifest_vendor_ecc384_sig,
	       sizeof(dst->manifest_vendor_ecc384_sig));
	memcpy(dst->manifest_vendor_lms_sig, src->manifest_vendor_lms_sig,
	       sizeof(dst->manifest_vendor_lms_sig));
	memcpy(dst->manifest_owner_ecc384_key, src->manifest_owner_ecc384_key,
	       sizeof(dst->manifest_owner_ecc384_key));
	memcpy(dst->manifest_owner_lms_key, src->manifest_owner_lms_key,
	       sizeof(dst->manifest_owner_lms_key));
	memcpy(dst->manifest_owner_ecc384_sig, src->manifest_owner_ecc384_sig,
	       sizeof(dst->manifest_owner_ecc384_sig));
	memcpy(dst->manifest_owner_lms_sig, src->manifest_owner_lms_sig,
	       sizeof(dst->manifest_owner_lms_sig));
	memcpy(dst->metadata_vendor_ecc384_sig,
	       src->metadata_vendor_ecc384_sig,
	       sizeof(dst->metadata_vendor_ecc384_sig));
	memcpy(dst->metadata_vendor_lms_sig, src->metadata_vendor_lms_sig,
	       sizeof(dst->metadata_vendor_lms_sig));
	memcpy(dst->metadata_owner_ecc384_sig,
	       src->metadata_owner_ecc384_sig,
	       sizeof(dst->metadata_owner_ecc384_sig));
	memcpy(dst->metadata_owner_lms_sig, src->metadata_owner_lms_sig,
	       sizeof(dst->metadata_owner_lms_sig));
}

static int cptra_set_candidate_manifest(const struct aspeed_soc_manifest *manifest)
{
	struct cptra_set_auth_manifest_input input = { 0 };
	struct cptra_set_auth_manifest_output output = { 0 };
	void *shared = (void *)IPC_CHANNEL_1_NS_CA35_IN_ADDR;
	int ret;

	if (!manifest->ime_count ||
	    manifest->ime_count > CPTRA_IMC_ENTRY_COUNT)
		return -EINVAL;

	input.manifest_size = sizeof(input.preamble) +
			      sizeof(input.metadata_entry_count) +
			      sizeof(input.metadata_entries);
	input.metadata_entry_count = manifest->ime_count;
	convert_preamble(&input.preamble, &manifest->preamble);
	memcpy(input.metadata_entries, manifest->ime,
	       sizeof(input.metadata_entries));
	memcpy(shared, &input, sizeof(input));

	ret = cptra_ipc_trigger(CPTRA_IPCCMD_SET_AUTH_MANIFEST);
	if (ret)
		return -EIO;

	ret = cptra_ipc_receive(CPTRA_IPC_RX_TYPE_EXTERNAL, &output,
				sizeof(output));
	if (ret) {
		printf("Recovery: Caliptra rejected authorization manifest (%d)\n",
		       ret);
		return -EKEYREJECTED;
	}

	return 0;
}

static int cptra_authorize_image(u32 fw_id, const void *image, u32 size)
{
	struct cptra_authorize_input input = { 0 };
	struct cptra_authorize_output output = { 0 };
	void *shared = (void *)IPC_CHANNEL_1_NS_CA35_IN_ADDR;
	int ret;

	ret = recovery_sha384(image, size, input.measurement);
	if (ret)
		return ret;

	memcpy(input.fw_id, &fw_id, sizeof(fw_id));
	input.source = AUTHORIZE_SOURCE_IN_REQUEST;
	/*
	 * Recovery authorizes candidates for programming, not execution.
	 * The subsequent normal boot measures the images that are loaded.
	 */
	input.flags = AUTHORIZE_SKIP_STASH;
	memcpy(shared, &input, sizeof(input));

	ret = cptra_ipc_trigger(CPTRA_IPCCMD_AUTHORIZE_AND_STASH);
	if (ret)
		return -EIO;

	ret = cptra_ipc_receive(CPTRA_IPC_RX_TYPE_EXTERNAL, &output,
				sizeof(output));
	if (ret || output.auth_req_result != AUTHORIZE_IMAGE) {
		printf("Recovery: image fw_id %#x was not authorized (%#x, %d)\n",
		       fw_id, output.auth_req_result, ret);
		return -EKEYREJECTED;
	}

	return 0;
}

static bool is_manifest_location_fw_id(u32 fw_id)
{
	return fw_id == FW_METADATA_LOCATION_FW_ID ||
	       fw_id == LEGACY_FW_METADATA_LOCATION_FW_ID;
}

static int verify_manifest_images(const struct recovery_flsh *flsh,
				  const struct aspeed_soc_manifest **verified)
{
	const struct flsh_image_info *manifest_info;
	const struct aspeed_soc_manifest *manifest;
	u32 i;
	int ret;

	manifest_info = find_flsh_image(flsh, FLSH_SOC_MANIFEST_ID);
	if (!manifest_info ||
	    manifest_info->size < sizeof(struct aspeed_soc_manifest)) {
		printf("Recovery: candidate has no complete SoC manifest\n");
		return -EINVAL;
	}

	manifest = (const void *)(flsh->base + manifest_info->offset);
	if (manifest->preamble.manifest_marker !=
	    CPTRA_AUTH_MANIFEST_MARKER) {
		printf("Recovery: invalid SoC manifest marker %#x\n",
		       manifest->preamble.manifest_marker);
		return -EINVAL;
	}

	if (!manifest->ime_count ||
	    manifest->ime_count > CPTRA_IMC_ENTRY_COUNT)
		return -EINVAL;

	for (i = 0; i < manifest->ime_count; i++) {
		if (manifest->ime[i].fw_id == CPTRA_DEBUG_FW_ID ||
		    manifest->ime[i].fw_id == CPTRA_DEBUG_MANIFEST_FW_ID) {
			printf("Recovery: debug authorization manifests are not accepted\n");
			return -EKEYREJECTED;
		}
	}

	ret = cptra_set_candidate_manifest(manifest);
	if (ret)
		return ret;

	/*
	 * Every known executable in FLSH must have a signed IME. Caliptra
	 * firmware is verified by its own boot flow and the SoC manifest is
	 * authenticated by SET_AUTH_MANIFEST, so neither has an image IME.
	 * Reject any other non-empty identifier which this verifier cannot
	 * classify.
	 */
	for (i = 0; i < flsh->header->image_count; i++) {
		u32 fw_id;
		u32 j;

		if (!flsh->images[i].size)
			continue;

		if (!identifier_to_fw_id(flsh->images[i].identifier, &fw_id)) {
			if (flsh->images[i].identifier == FLSH_CALIPTRA_FW_ID)
				continue;

			printf("Recovery: unsupported FLSH image %#x\n",
			       flsh->images[i].identifier);
			return -EKEYREJECTED;
		}

		if (!fw_id)
			continue;

		for (j = 0; j < manifest->ime_count; j++)
			if (manifest->ime[j].fw_id == fw_id)
				break;

		if (j == manifest->ime_count) {
			printf("Recovery: FLSH image fw_id %#x has no signed IME\n",
			       fw_id);
			return -EKEYREJECTED;
		}
	}

	for (i = 0; i < manifest->ime_count; i++) {
		const struct flsh_image_info *image;
		u32 identifier;
		u32 fw_id = manifest->ime[i].fw_id;

		if (is_manifest_location_fw_id(fw_id))
			continue;

		if (!fw_id_to_identifier(fw_id, &identifier)) {
			printf("Recovery: unsupported manifest fw_id %#x\n", fw_id);
			return -EINVAL;
		}

		if (!fw_id)
			continue;

		image = find_flsh_image(flsh, identifier);
		if (!image || !image->size) {
			printf("Recovery: manifest image fw_id %#x is missing\n",
			       fw_id);
			return -EINVAL;
		}

		ret = cptra_authorize_image(fw_id,
					    flsh->base + image->offset,
					    image->size);
		if (ret)
			return ret;
	}

	*verified = manifest;
	return 0;
}

static int get_fw_location(const struct aspeed_soc_manifest *manifest,
			   struct recovery_fw_location *location)
{
	u32 i;

	location->metadata_offset = RECOVERY_METADATA_OFFSET;
	location->metadata_size = RECOVERY_METADATA_SIZE;
	location->manifest_offset = RECOVERY_FW_MANIFEST_OFFSET;
	location->manifest_size = RECOVERY_FW_MANIFEST_MAX_SIZE;

	for (i = 0; i < manifest->ime_count; i++) {
		const u8 *record;
		u32 metadata_offset;
		u32 metadata_size;
		u32 manifest_offset;
		u32 manifest_size;

		if (manifest->ime[i].fw_id != FW_METADATA_LOCATION_FW_ID)
			continue;

		record = manifest->ime[i].digest;
		if (memcmp(record, "FMLC", 4) ||
		    get_unaligned_le32(record + 4) != RECOVERY_FMLC_VERSION) {
			printf("Recovery: invalid firmware metadata location record\n");
			return -EINVAL;
		}

		metadata_offset = get_unaligned_le32(record + 8);
		metadata_size = get_unaligned_le32(record + 12);
		manifest_offset = get_unaligned_le32(record + 16);
		manifest_size = get_unaligned_le32(record + 20);
		if (metadata_offset % RECOVERY_METADATA_SIZE ||
		    metadata_size != RECOVERY_METADATA_SIZE ||
		    manifest_offset != metadata_offset + metadata_size ||
		    !manifest_size ||
		    manifest_size > RECOVERY_FW_MANIFEST_MAX_SIZE ||
		    !range_valid(metadata_offset, metadata_size,
				 RECOVERY_FIRMWARE_SIZE) ||
		    !range_valid(manifest_offset, manifest_size,
				 RECOVERY_FIRMWARE_SIZE)) {
			printf("Recovery: firmware metadata location is out of bounds\n");
			return -EINVAL;
		}

		location->metadata_offset = metadata_offset;
		location->metadata_size = metadata_size;
		location->manifest_offset = manifest_offset;
		location->manifest_size = manifest_size;
		break;
	}

	return 0;
}

static const struct recovery_metadata_hash *
find_metadata_hash(const u8 *metadata, u8 count, u32 fw_id)
{
	const struct recovery_metadata_hash *entries =
		(const void *)(metadata + RECOVERY_METADATA_HASH_OFFSET);
	u32 i;

	for (i = 0; i < count; i++)
		if (((entries[i].ap_info0 >> 1) & 0x7f) == fw_id)
			return &entries[i];

	return NULL;
}

static int verify_firmware_images(const u8 *candidate,
				  const struct recovery_fw_location *location)
{
	const struct aspeed_soc_manifest *manifest;
	const u8 *metadata = candidate + location->metadata_offset;
	bool seen[RECOVERY_FW_ID_LAST + 1] = { false };
	u8 metadata_count;
	u32 i;
	int ret;

	if (get_unaligned_le16(metadata) != 0 ||
	    get_unaligned_le16(metadata + 2) != RECOVERY_METADATA_REVISION) {
		printf("Recovery: invalid NV metadata header\n");
		return -EINVAL;
	}

	metadata_count = metadata[13];
	if (!metadata_count || metadata_count > RECOVERY_METADATA_HASH_COUNT) {
		printf("Recovery: invalid NV metadata image count %u\n",
		       metadata_count);
		return -EINVAL;
	}

	manifest = (const void *)(candidate + location->manifest_offset);
	if (location->manifest_size < sizeof(*manifest) ||
	    manifest->preamble.manifest_marker !=
	    CPTRA_AUTH_MANIFEST_MARKER ||
	    !manifest->ime_count ||
	    manifest->ime_count > CPTRA_IMC_ENTRY_COUNT) {
		printf("Recovery: invalid firmware authorization manifest\n");
		return -EINVAL;
	}

	for (i = 0; i < manifest->ime_count; i++) {
		u32 fw_id = manifest->ime[i].fw_id;

		if (fw_id == CPTRA_DEBUG_FW_ID ||
		    fw_id == CPTRA_DEBUG_MANIFEST_FW_ID) {
			printf("Recovery: debug firmware manifests are not accepted\n");
			return -EKEYREJECTED;
		}

		if (fw_id < RECOVERY_FW_ID_FIRST ||
		    fw_id > RECOVERY_FW_ID_LAST) {
			printf("Recovery: unsupported firmware manifest fw_id %#x\n",
			       fw_id);
			return -EINVAL;
		}

		if (seen[fw_id]) {
			printf("Recovery: duplicate firmware manifest fw_id %#x\n",
			       fw_id);
			return -EINVAL;
		}
		seen[fw_id] = true;
	}

	for (i = RECOVERY_FW_ID_FIRST; i <= RECOVERY_FW_ID_LAST; i++) {
		if (!seen[i]) {
			printf("Recovery: required firmware fw_id %#x is missing\n", i);
			return -EKEYREJECTED;
		}
	}

	ret = cptra_set_candidate_manifest(manifest);
	if (ret)
		return ret;

	for (i = 0; i < manifest->ime_count; i++) {
		const struct recovery_metadata_hash *entry = NULL;
		const void *image;
		u8 digest[48];
		u32 fw_id = manifest->ime[i].fw_id;
		u32 offset;
		u32 size;

		if ((manifest->ime[i].flags & 0x3) !=
		    AUTHORIZE_SOURCE_IN_REQUEST) {
			printf("Recovery: invalid image source for fw_id %#x\n",
			       fw_id);
			return -EINVAL;
		}

		if (fw_id == RECOVERY_FW_ID_METADATA) {
			offset = location->metadata_offset;
			size = location->metadata_size;
		} else {
			entry = find_metadata_hash(metadata, metadata_count, fw_id);
			if (!entry) {
				printf("Recovery: NV metadata has no fw_id %#x extent\n",
				       fw_id);
				return -EINVAL;
			}
			offset = entry->offset;
			size = entry->length;
		}

		if (!size || (offset & (SZ_4K - 1)) ||
		    (size & (SZ_4K - 1)) ||
		    !range_valid(offset, size, RECOVERY_FIRMWARE_SIZE)) {
			printf("Recovery: invalid firmware extent for fw_id %#x\n",
			       fw_id);
			return -EINVAL;
		}

		image = candidate + offset;
		ret = recovery_sha384(image, size, digest);
		if (ret)
			return ret;
		if (memcmp(digest, manifest->ime[i].digest, sizeof(digest))) {
			printf("Recovery: signed digest mismatch for fw_id %#x\n",
			       fw_id);
			return -EKEYREJECTED;
		}

		if (manifest->ime[i].flags & RECOVERY_IME_IGNORE_AUTH) {
			if (fw_id != RECOVERY_FW_ID_CERT_STORE) {
				printf("Recovery: auth bypass is not allowed for fw_id %#x\n",
				       fw_id);
				return -EKEYREJECTED;
			}
			continue;
		}

		ret = cptra_authorize_image(fw_id, image, size);
		if (ret)
			return ret;
	}

	return 0;
}

static int verify_candidate(const void *candidate)
{
	struct recovery_flsh outer;
	struct recovery_flsh selected;
	const struct flsh_image_info *fmc;
	const struct flsh_image_info *outer_manifest_info;
	const struct aspeed_soc_manifest *boot_manifest;
	const struct aspeed_soc_manifest *location_manifest;
	struct recovery_fw_location location;
	int ret;

	ret = validate_flsh(candidate, RECOVERY_FIRMWARE_SIZE, &outer);
	if (ret)
		return ret;

	fmc = find_flsh_image(&outer, FLSH_FMC_MANIFEST_ID);
	if (fmc) {
		ret = validate_flsh(outer.base + fmc->offset, fmc->size,
				    &selected);
		if (ret) {
			printf("Recovery: nested FMC FLSH is invalid\n");
			return ret;
		}
		printf("Recovery: verifying nested FMC authorization manifest\n");
	} else {
		selected = outer;
		printf("Recovery: verifying legacy combined authorization manifest\n");
	}

	ret = verify_manifest_images(&selected, &boot_manifest);
	if (ret)
		return ret;

	/*
	 * FMLC is a boot-container layout record. In the split-FMC format it
	 * remains in the outer manifest, while executable authorization uses
	 * the nested manifest.
	 */
	location_manifest = boot_manifest;
	outer_manifest_info = find_flsh_image(&outer, FLSH_SOC_MANIFEST_ID);
	if (fmc && outer_manifest_info &&
	    outer_manifest_info->size >= sizeof(*location_manifest)) {
		const struct aspeed_soc_manifest *outer_manifest =
			(const void *)(outer.base + outer_manifest_info->offset);

		if (outer_manifest->preamble.manifest_marker ==
		    CPTRA_AUTH_MANIFEST_MARKER &&
		    outer_manifest->ime_count &&
		    outer_manifest->ime_count <= CPTRA_IMC_ENTRY_COUNT)
			location_manifest = outer_manifest;
	}

	ret = get_fw_location(location_manifest, &location);
	if (ret)
		return ret;

	printf("Recovery: verifying firmware authorization manifest and images\n");
	return verify_firmware_images(candidate, &location);
}

static void recovery_print_timing(const char *phase, int chip_select,
				  ulong start)
{
	ulong elapsed = get_timer(start);

	if (chip_select >= 0)
		printf("Recovery timing: cs=%d phase=%s elapsed=%lu.%03lus\n",
		       chip_select, phase, elapsed / 1000, elapsed % 1000);
	else
		printf("Recovery timing: phase=%s elapsed=%lu.%03lus\n",
		       phase, elapsed / 1000, elapsed % 1000);
}

static int erase_recovery_state(struct spi_flash *flash, int chip_select)
{
	int ret;

	printf("Recovery: erasing SPI %d:%d debug token and PDS\n",
	       RECOVERY_SPI_BUS, chip_select);
	ret = spi_flash_erase(flash, RECOVERY_DEBUG_TOKEN_OFFSET,
			      RECOVERY_DEBUG_TOKEN_SIZE);
	if (ret)
		return ret;

	return spi_flash_erase(flash, RECOVERY_PDS_OFFSET,
			       RECOVERY_PDS_SIZE);
}

static int unlock_recovery_flash(struct spi_flash *flash, int chip_select)
{
	int ret;

	/*
	 * Some supported flashes have no U-Boot lock-control implementation.
	 * Recovery has historically programmed those parts directly, so lack of
	 * optional protection control must not block USB/UART recovery.
	 *
	 * Check the callbacks directly: -EOPNOTSUPP from spi_flash_protect() can
	 * also come from an implemented unlock callback and must remain fatal.
	 */
	if (!flash->flash_lock || !flash->flash_unlock) {
		printf("Recovery: SPI %d:%d has no lock-control support; continuing\n",
		       RECOVERY_SPI_BUS, chip_select);
		ret = 0;
	} else {
		ret = spi_flash_protect(flash, 0, flash->size, false);
	}
	if (ret) {
		printf("Recovery: failed to unlock SPI %d:%d: %d\n",
		       RECOVERY_SPI_BUS, chip_select, ret);
	}
	return ret;
}

static int snapshot_fw_logs(int chip_select, void *buf)
{
	struct spi_flash *flash;
	int ret;

	flash = spi_flash_probe(RECOVERY_SPI_BUS, chip_select,
				RECOVERY_SPI_SPEED, SPI_MODE_0);
	if (!flash)
		return -ENODEV;

	if (flash->size < RECOVERY_FW_LOG_OFFSET + RECOVERY_FW_LOG_SIZE) {
		ret = -ENOSPC;
		goto out;
	}

	ret = spi_flash_read(flash, RECOVERY_FW_LOG_OFFSET,
			     RECOVERY_FW_LOG_SIZE, buf);
out:
	spi_flash_free(flash);
	return ret;
}

/*
 * Prepare a recovery-local 64 KiB erase mode. The flash remains configured
 * for 4 KiB erase everywhere else, including erase_recovery_state().
 */
static int recovery_update_init(struct recovery_update_state *state,
				struct spi_flash *flash,
				const void *candidate)
{
	BUILD_BUG_ON(RECOVERY_FIRMWARE_SIZE % RECOVERY_UPDATE_BLOCK_SIZE);
	BUILD_BUG_ON(RECOVERY_FIRMWARE_SIZE / RECOVERY_UPDATE_BLOCK_SIZE !=
		     RECOVERY_UPDATE_BLOCK_COUNT);
	BUILD_BUG_ON(RECOVERY_RANGES_OVERLAP(0, RECOVERY_FIRMWARE_SIZE,
					     AST2700_PQ_CERT_OFFSET,
					     AST2700_PQ_CERT_SIZE));
	BUILD_BUG_ON(RECOVERY_RANGES_OVERLAP(RECOVERY_FW_LOG_OFFSET,
					     RECOVERY_FW_LOG_SIZE,
					     AST2700_PQ_CERT_OFFSET,
					     AST2700_PQ_CERT_SIZE));
	BUILD_BUG_ON(RECOVERY_RANGES_OVERLAP(RECOVERY_DEBUG_TOKEN_OFFSET,
					     RECOVERY_DEBUG_TOKEN_SIZE,
					     AST2700_PQ_CERT_OFFSET,
					     AST2700_PQ_CERT_SIZE));
	BUILD_BUG_ON(RECOVERY_RANGES_OVERLAP(RECOVERY_PDS_OFFSET,
					     RECOVERY_PDS_SIZE,
					     AST2700_PQ_CERT_OFFSET,
					     AST2700_PQ_CERT_SIZE));

	memset(state, 0, sizeof(*state));
	state->flash = flash;
	state->candidate = candidate;

	if (!flash->page_size ||
	    RECOVERY_UPDATE_BLOCK_SIZE % flash->page_size) {
		printf("Recovery: unsupported SPI page size %u\n",
		       flash->page_size);
		return -EINVAL;
	}

	state->compare_buf = memalign(ARCH_DMA_MINALIGN,
				      RECOVERY_UPDATE_BLOCK_SIZE);
	if (!state->compare_buf)
		return -ENOMEM;

	state->saved_erase_opcode = flash->erase_opcode;
	state->saved_erasesize = flash->mtd.erasesize;
	flash->erase_opcode = SPINOR_OP_SE_4B;
	flash->mtd.erasesize = RECOVERY_UPDATE_BLOCK_SIZE;
	state->erase_mode_set = true;
	state->start_ms = get_timer(0);
	state->last_progress_ms = state->start_ms;

	printf("Recovery: firmware updater erase size 64 KiB, opcode %#x",
	       flash->erase_opcode);
	printf(" (probe default %u KiB)\n",
	       state->saved_erasesize / SZ_1K);

	return 0;
}

static void recovery_update_cleanup(struct recovery_update_state *state)
{
	if (state->flash && state->erase_mode_set) {
		state->flash->erase_opcode = state->saved_erase_opcode;
		state->flash->mtd.erasesize = state->saved_erasesize;
		state->erase_mode_set = false;
	}
	free(state->compare_buf);
	state->compare_buf = NULL;
}

static int recovery_update_fail(struct recovery_update_state *state,
				const char *phase, u8 dfu_status, int ret)
{
	state->failure_phase = phase;
	state->dfu_status = dfu_status;
	return ret;
}

static int recovery_update_advance_block(struct recovery_update_state *state)
{
	state->offset += RECOVERY_UPDATE_BLOCK_SIZE;
	state->program_offset = 0;
	state->phase = RECOVERY_UPDATE_COMPARE;
	if (get_timer(state->last_progress_ms) >= 1000 ||
	    state->offset == RECOVERY_FIRMWARE_SIZE) {
		printf("Recovery: updating %u%%\n",
		       (u32)((u64)state->offset * 100 /
			     RECOVERY_FIRMWARE_SIZE));
		state->last_progress_ms = get_timer(0);
	}
	schedule();

	return state->offset == RECOVERY_FIRMWARE_SIZE ? 0 : -EINPROGRESS;
}

/*
 * Process one bounded operation: compare one 64 KiB block, erase that block,
 * or program at most one 4 KiB page group. Returning -EINPROGRESS means more
 * work remains; zero means complete, and any other value is an operation
 * failure. The erase itself may exceed the desired 100 ms gadget cadence
 * because the flash cell latency cannot be subdivided.
 */
static int recovery_update_step(struct recovery_update_state *state)
{
	struct spi_flash *flash = state->flash;
	const u8 *block = state->candidate + state->offset;
	u32 program_end;
	u32 page_offset;
	ulong phase_start;
	int ret;

	if (state->offset >= RECOVERY_FIRMWARE_SIZE)
		return 0;

	switch (state->phase) {
	case RECOVERY_UPDATE_COMPARE:
		phase_start = get_timer(0);
		ret = spi_flash_read(flash, state->offset,
				     RECOVERY_UPDATE_BLOCK_SIZE,
				     state->compare_buf);
		state->compare_ms += get_timer(phase_start);
		if (ret)
			return recovery_update_fail(state, "read-compare",
						    DFU_STATUS_errFIRMWARE,
						    ret);

		for (page_offset = 0;
		     page_offset < RECOVERY_UPDATE_BLOCK_SIZE;
		     page_offset += flash->page_size) {
			state->candidate_pages++;
			if (!memchr_inv(block + page_offset, 0xff,
					flash->page_size))
				state->candidate_ff_pages++;
		}

		if (!memcmp(state->compare_buf, block,
			    RECOVERY_UPDATE_BLOCK_SIZE)) {
			state->skipped += RECOVERY_UPDATE_BLOCK_SIZE;
			return recovery_update_advance_block(state);
		}

		state->program_without_ff_skip +=
			RECOVERY_UPDATE_BLOCK_SIZE;
		state->phase = RECOVERY_UPDATE_ERASE;
		return -EINPROGRESS;

	case RECOVERY_UPDATE_ERASE:
		phase_start = get_timer(0);
		ret = spi_flash_erase(flash, state->offset,
				      RECOVERY_UPDATE_BLOCK_SIZE);
		state->erase_ms += get_timer(phase_start);
		if (ret)
			return recovery_update_fail(state, "erase",
						    DFU_STATUS_errERASE,
						    ret);

		state->phase = RECOVERY_UPDATE_PROGRAM;
		return -EINPROGRESS;

	case RECOVERY_UPDATE_PROGRAM:
		program_end = min_t(u32, state->program_offset + SZ_4K,
				    RECOVERY_UPDATE_BLOCK_SIZE);
		phase_start = get_timer(0);
		for (page_offset = state->program_offset;
		     page_offset < program_end;
		     page_offset += flash->page_size) {
			const u8 *page = block + page_offset;

			if (!memchr_inv(page, 0xff, flash->page_size))
				continue;

			ret = spi_flash_write(flash,
					      state->offset + page_offset,
					      flash->page_size, page);
			if (ret) {
				state->program_ms += get_timer(phase_start);
				return recovery_update_fail(state, "program",
							    DFU_STATUS_errWRITE,
							    ret);
			}
			state->programmed += flash->page_size;
		}
		state->program_ms += get_timer(phase_start);
		state->program_offset = program_end;
		if (state->program_offset == RECOVERY_UPDATE_BLOCK_SIZE)
			return recovery_update_advance_block(state);
		schedule();
		return -EINPROGRESS;
	}

	return recovery_update_fail(state, "program",
				    DFU_STATUS_errFIRMWARE, -EINVAL);
}

static void recovery_update_report(const struct recovery_update_state *state)
{
	size_t changed = RECOVERY_FIRMWARE_SIZE - state->skipped;
	ulong delta = get_timer(state->start_ms);
	ulong speed = delta ?
		(ulong)((u64)RECOVERY_FIRMWARE_SIZE * 1000 / delta) : 0;

	printf("%zu bytes written, %zu bytes skipped", changed,
	       state->skipped);
	printf(" in %lu.%03lus, speed %lu B/s\n",
	       delta / 1000, delta % 1000, speed);
	printf("Recovery: candidate 0xFF page density %zu/%zu (%u.%02u%%)\n",
	       state->candidate_ff_pages, state->candidate_pages,
	       (u32)((u64)state->candidate_ff_pages * 10000 /
		     state->candidate_pages) / 100,
	       (u32)((u64)state->candidate_ff_pages * 10000 /
		     state->candidate_pages) % 100);
	printf("Recovery program bytes: without-0xFF-skip=%zu",
	       state->program_without_ff_skip);
	printf(" with-0xFF-skip=%zu saved=%zu\n", state->programmed,
	       state->program_without_ff_skip - state->programmed);
	printf("SPI update phases: read-compare=%lu.%03lus erase=%lu.%03lus",
	       state->compare_ms / 1000, state->compare_ms % 1000,
	       state->erase_ms / 1000, state->erase_ms % 1000);
	printf(" program=%lu.%03lus\n",
	       state->program_ms / 1000, state->program_ms % 1000);
}

static bool recovery_phase_terminal(enum recovery_phase phase)
{
	return phase == RECOVERY_PHASE_DONE || phase == RECOVERY_PHASE_FAILED;
}

static const char *recovery_target_name(int target)
{
	if (target == RECOVERY_TARGET_BOTH)
		return "both";

	return target == 0 ? "0" : "1";
}

static u8 recovery_auth_failure_status(int ret)
{
	switch (ret) {
	case -EINVAL:
	case -EBADMSG:
	case -EKEYREJECTED:
		return DFU_STATUS_errVERIFY;
	default:
		return DFU_STATUS_errFIRMWARE;
	}
}

static void recovery_job_cleanup(struct recovery_dfu_state *state)
{
	int cs;

	if (state->update) {
		recovery_update_cleanup(state->update);
		free(state->update);
		state->update = NULL;
	}
	if (state->hash_ctx) {
		state->hash_algo->hash_finish(state->hash_algo, state->hash_ctx,
					      state->actual_digest,
					      sizeof(state->actual_digest));
		state->hash_ctx = NULL;
	}
	free(state->readback_buf);
	state->readback_buf = NULL;
	for (cs = 0; cs <= 1; cs++) {
		if (state->flashes[cs]) {
			spi_flash_free(state->flashes[cs]);
			state->flashes[cs] = NULL;
		}
	}
}

static void recovery_job_finish(struct recovery_dfu_state *state, int ret)
{
	ulong elapsed;

	if (recovery_phase_terminal(state->phase))
		return;

	state->result = ret;
	state->phase = ret ? RECOVERY_PHASE_FAILED : RECOVERY_PHASE_DONE;
	elapsed = get_timer(state->total_start);
	if (ret) {
		printf("RECOVERY: COMPLETE cs=%s result=FAIL phase=%s status=%#x "
		       "elapsed=%lu.%03lus\n",
		       recovery_target_name(state->chip_select),
		       state->failure_phase, state->dfu_status,
		       elapsed / 1000, elapsed % 1000);
	} else {
		printf("RECOVERY: COMPLETE cs=%s result=OK elapsed=%lu.%03lus\n",
		       recovery_target_name(state->chip_select),
		       elapsed / 1000, elapsed % 1000);
	}
	recovery_job_cleanup(state);
}

static void recovery_job_fail(struct recovery_dfu_state *state,
			      const char *phase, u8 status, int ret)
{
	state->failure_phase = phase;
	state->dfu_status = status;
	recovery_job_finish(state, ret ? ret : -EIO);
}

static int recovery_job_start(struct recovery_dfu_state *state, int target,
			      const void *candidate)
{
	if (target < 0 || target > RECOVERY_TARGET_BOTH || !candidate)
		return -EINVAL;

	state->chip_select = target;
	state->candidate = candidate;
	state->cur_cs = target == RECOVERY_TARGET_BOTH ? 0 : target;
	state->phase = RECOVERY_PHASE_AUTH;
	state->dfu_status = DFU_STATUS_OK;
	state->failure_phase = "authenticate";
	state->total_start = get_timer(0);
	state->phase_start = state->total_start;
	state->last_progress_ms = state->total_start;
	printf("Recovery: authenticating candidate before SPI mutation\n");

	return 0;
}

static int recovery_readback_init(struct recovery_dfu_state *state)
{
	int ret;

	ret = hash_progressive_lookup_algo("sha384", &state->hash_algo);
	if (ret)
		return ret;
	ret = state->hash_algo->hash_init(state->hash_algo, &state->hash_ctx);
	if (ret)
		return ret;

	state->readback_buf = memalign(ARCH_DMA_MINALIGN,
				       RECOVERY_READBACK_CHUNK);
	if (!state->readback_buf) {
		state->hash_algo->hash_finish(state->hash_algo, state->hash_ctx,
					      state->actual_digest,
					      sizeof(state->actual_digest));
		state->hash_ctx = NULL;
		return -ENOMEM;
	}
	state->readback_offset = 0;
	state->last_progress_ms = get_timer(0);
	state->phase_start = state->last_progress_ms;
	printf("Recovery: verifying SPI readback\n");

	return 0;
}

static void recovery_next_program_target(struct recovery_dfu_state *state)
{
	if (state->chip_select == RECOVERY_TARGET_BOTH && state->cur_cs == 0) {
		state->cur_cs = 1;
		state->phase = RECOVERY_PHASE_PROGRAM;
		return;
	}

	recovery_job_finish(state, 0);
}

static void recovery_job_step(struct recovery_dfu_state *state)
{
	struct spi_flash *flash;
	u32 size;
	bool last;
	int ret;

	if (recovery_phase_terminal(state->phase) ||
	    state->phase == RECOVERY_PHASE_IDLE)
		return;

	switch (state->phase) {
	case RECOVERY_PHASE_AUTH:
		state->failure_phase = "authenticate";
		state->dfu_status = DFU_STATUS_errVERIFY;
		state->phase_start = get_timer(0);
		ret = verify_candidate(state->candidate);
		recovery_print_timing("authenticate", -1, state->phase_start);
		if (ret) {
			state->dfu_status = recovery_auth_failure_status(ret);
			recovery_job_finish(state, ret);
			return;
		}
		state->phase = RECOVERY_PHASE_DIGEST;
		return;

	case RECOVERY_PHASE_DIGEST:
		state->failure_phase = "candidate-sha";
		state->dfu_status = DFU_STATUS_errFIRMWARE;
		if (!state->hash_ctx) {
			ret = hash_progressive_lookup_algo("sha384",
							   &state->hash_algo);
			if (ret) {
				recovery_job_finish(state, ret);
				return;
			}
			ret = state->hash_algo->hash_init(state->hash_algo,
							  &state->hash_ctx);
			if (ret) {
				recovery_job_finish(state, ret);
				return;
			}
			state->readback_offset = 0;
			state->phase_start = get_timer(0);
		}
		size = min_t(u32, RECOVERY_READBACK_CHUNK,
			     RECOVERY_FIRMWARE_SIZE - state->readback_offset);
		last = state->readback_offset + size ==
		       RECOVERY_FIRMWARE_SIZE;
		ret = state->hash_algo->hash_update(
			state->hash_algo, state->hash_ctx,
			state->candidate + state->readback_offset, size, last);
		if (ret) {
			recovery_job_finish(state, ret);
			return;
		}
		state->readback_offset += size;
		if (!last)
			return;
		ret = state->hash_algo->hash_finish(state->hash_algo,
						    state->hash_ctx,
						    state->expected_digest,
						    sizeof(state->expected_digest));
		state->hash_ctx = NULL;
		recovery_print_timing("candidate-sha", -1,
				      state->phase_start);
		if (ret) {
			recovery_job_finish(state, ret);
			return;
		}
		state->digest_valid = true;
		state->cur_cs = state->chip_select == RECOVERY_TARGET_BOTH ?
				0 : state->chip_select;
		state->phase = RECOVERY_PHASE_UNLOCK;
		return;

	case RECOVERY_PHASE_UNLOCK:
		state->failure_phase = "unlock";
		state->dfu_status = DFU_STATUS_errTARGET;
		state->phase_start = get_timer(0);
		flash = spi_flash_probe(RECOVERY_SPI_BUS, state->cur_cs,
					RECOVERY_SPI_SPEED, SPI_MODE_0);
		state->flashes[state->cur_cs] = flash;
		if (!flash) {
			printf("Recovery: failed to probe SPI %d:%d\n",
			       RECOVERY_SPI_BUS, state->cur_cs);
			recovery_job_finish(state, -ENODEV);
			return;
		}
		if (flash->size < RECOVERY_FULL_FLASH_SIZE) {
			printf("Recovery: SPI flash is too small for recovery\n");
			recovery_job_finish(state, -ENOSPC);
			return;
		}
		ret = unlock_recovery_flash(flash, state->cur_cs);
		recovery_print_timing("unlock", state->cur_cs,
				      state->phase_start);
		if (ret) {
			recovery_job_finish(state, ret);
			return;
		}
		if (state->chip_select == RECOVERY_TARGET_BOTH &&
		    state->cur_cs == 0) {
			state->cur_cs = 1;
			return;
		}
		state->cur_cs = state->chip_select == RECOVERY_TARGET_BOTH ?
				0 : state->chip_select;
		state->phase = RECOVERY_PHASE_ERASE_STATE;
		return;

	case RECOVERY_PHASE_ERASE_STATE:
		state->failure_phase = "erase-state";
		state->dfu_status = DFU_STATUS_errERASE;
		state->phase_start = get_timer(0);
		ret = erase_recovery_state(state->flashes[state->cur_cs],
					   state->cur_cs);
		recovery_print_timing("erase-state", state->cur_cs,
				      state->phase_start);
		if (ret) {
			recovery_job_finish(state, ret);
			return;
		}
		if (state->chip_select == RECOVERY_TARGET_BOTH &&
		    state->cur_cs == 0) {
			state->cur_cs = 1;
			return;
		}
		state->cur_cs = state->chip_select == RECOVERY_TARGET_BOTH ?
				0 : state->chip_select;
		state->phase = RECOVERY_PHASE_PROGRAM;
		return;

	case RECOVERY_PHASE_PROGRAM:
		flash = state->flashes[state->cur_cs];
		if (!state->update) {
			printf("Recovery: updating SPI %d:%d firmware region\n",
			       RECOVERY_SPI_BUS, state->cur_cs);
			state->update = calloc(1, sizeof(*state->update));
			if (!state->update) {
				recovery_job_fail(state, "program",
						  DFU_STATUS_errFIRMWARE,
						  -ENOMEM);
				return;
			}
			ret = recovery_update_init(state->update, flash,
						   state->candidate);
			if (ret) {
				recovery_job_fail(state, "program",
						  DFU_STATUS_errFIRMWARE, ret);
				return;
			}
			state->phase_start = get_timer(0);
		}
		ret = recovery_update_step(state->update);
		if (ret == -EINPROGRESS)
			return;
		if (ret) {
			recovery_job_fail(state,
					  state->update->failure_phase ?: "program",
					  state->update->dfu_status ?:
					  DFU_STATUS_errWRITE, ret);
			return;
		}
		recovery_update_report(state->update);
		recovery_print_timing("update", state->cur_cs,
				      state->phase_start);
		recovery_update_cleanup(state->update);
		free(state->update);
		state->update = NULL;
		ret = recovery_readback_init(state);
		if (ret) {
			recovery_job_fail(state, "readback",
					  DFU_STATUS_errFIRMWARE, ret);
			return;
		}
		state->phase = RECOVERY_PHASE_READBACK;
		return;

	case RECOVERY_PHASE_READBACK:
		flash = state->flashes[state->cur_cs];
		size = min_t(u32, RECOVERY_READBACK_CHUNK,
			     RECOVERY_FIRMWARE_SIZE - state->readback_offset);
		last = state->readback_offset + size ==
		       RECOVERY_FIRMWARE_SIZE;
		ret = spi_flash_read(flash, state->readback_offset, size,
				     state->readback_buf);
		if (ret) {
			recovery_job_fail(state, "readback",
					  DFU_STATUS_errFIRMWARE, ret);
			return;
		}
		ret = state->hash_algo->hash_update(state->hash_algo,
						    state->hash_ctx,
						    state->readback_buf, size,
						    last);
		if (ret) {
			recovery_job_fail(state, "readback",
					  DFU_STATUS_errFIRMWARE, ret);
			return;
		}
		state->readback_offset += size;
		if (get_timer(state->last_progress_ms) >= 1000 || last) {
			printf("Recovery: readback %u%%\n",
			       (u32)((u64)state->readback_offset * 100 /
				     RECOVERY_FIRMWARE_SIZE));
			state->last_progress_ms = get_timer(0);
		}
		if (!last)
			return;

		ret = state->hash_algo->hash_finish(state->hash_algo,
						    state->hash_ctx,
						    state->actual_digest,
						    sizeof(state->actual_digest));
		state->hash_ctx = NULL;
		free(state->readback_buf);
		state->readback_buf = NULL;
		recovery_print_timing("readback", state->cur_cs,
				      state->phase_start);
		if (ret) {
			recovery_job_fail(state, "readback",
					  DFU_STATUS_errFIRMWARE, ret);
			return;
		}
		if (memcmp(state->expected_digest, state->actual_digest,
			   sizeof(state->expected_digest))) {
			printf("Recovery: SPI readback digest mismatch\n");
			recovery_job_fail(state, "readback",
					  DFU_STATUS_errVERIFY, -EIO);
			return;
		}
		printf("Recovery: SPI %d:%d programming and readback verified\n",
		       RECOVERY_SPI_BUS, state->cur_cs);
		recovery_next_program_target(state);
		return;

	case RECOVERY_PHASE_DONE:
	case RECOVERY_PHASE_FAILED:
	case RECOVERY_PHASE_IDLE:
		return;
	}
}

static int verify_and_program_candidate(int target, const void *candidate)
{
	struct recovery_dfu_state state = { 0 };
	int ret;

	ret = recovery_job_start(&state, target, candidate);
	if (ret)
		return ret;

	while (!recovery_phase_terminal(state.phase)) {
		recovery_job_step(&state);
		schedule();
	}

	return state.result;
}

static int parse_recovery_target(const char *arg)
{
	ulong target;

	if (!strcmp(arg, "both"))
		return RECOVERY_TARGET_BOTH;

	target = hextoul(arg, NULL);
	return target <= 1 ? target : -EINVAL;
}

void dfu_initiated_callback(struct dfu_entity *dfu)
{
	if (!recovery_dfu.active)
		return;

	if (!strcmp(dfu->name, "fw_logs_cs0") ||
	    !strcmp(dfu->name, "fw_logs_cs1")) {
		if (!dfu->r_left) {
			printf("Recovery: firmware log DFU targets are read-only\n");
			recovery_dfu.complete = true;
			recovery_dfu.chip_select =
				!strcmp(dfu->name, "fw_logs_cs0") ? 0 : 1;
			recovery_dfu.total_start = get_timer(0);
			recovery_job_fail(&recovery_dfu, "target",
					  DFU_STATUS_errTARGET, -EINVAL);
		}
		return;
	}

	if (strcmp(dfu->name, "recovery_cs0") &&
	    strcmp(dfu->name, "recovery_cs1") &&
	    strcmp(dfu->name, "recovery_both")) {
		dfu_manifest_set_error(DFU_STATUS_errTARGET);
		return;
	}

	if (recovery_dfu.complete) {
		printf("Recovery: only one image may be transferred per session\n");
		dfu_manifest_set_error(DFU_STATUS_errFIRMWARE);
	}
}

void dfu_flush_callback(struct dfu_entity *dfu)
{
	/* Recovery jobs are armed by the entity's flush_medium callback. */
}

static int recovery_dfu_flush_medium(struct dfu_entity *dfu)
{
	int target;
	int ret;

	if (!recovery_dfu.active)
		return 0;

	if (!strcmp(dfu->name, "recovery_cs0"))
		target = 0;
	else if (!strcmp(dfu->name, "recovery_cs1"))
		target = 1;
	else if (!strcmp(dfu->name, "recovery_both"))
		target = RECOVERY_TARGET_BOTH;
	else {
		recovery_dfu.complete = true;
		recovery_dfu.chip_select = 0;
		recovery_dfu.total_start = get_timer(0);
		recovery_job_fail(&recovery_dfu, "target",
				  DFU_STATUS_errTARGET, -EINVAL);
		return 0;
	}

	if (recovery_dfu.complete) {
		printf("Recovery: rejecting a second image transfer\n");
		return -EBUSY;
	}

	recovery_dfu.received = dfu->offset;
	recovery_dfu.complete = true;
	recovery_dfu.chip_select = target;
	if (recovery_dfu.received != RECOVERY_FIRMWARE_SIZE) {
		printf("Recovery: incomplete DFU image (%#llx of %#x bytes)\n",
		       recovery_dfu.received, RECOVERY_FIRMWARE_SIZE);
		recovery_dfu.total_start = get_timer(0);
		recovery_job_fail(&recovery_dfu, "download",
				  DFU_STATUS_errFIRMWARE, -EINVAL);
		return 0;
	}

	ret = recovery_job_start(&recovery_dfu, target,
				 recovery_dfu.candidate);
	if (ret) {
		recovery_dfu.total_start = get_timer(0);
		recovery_job_fail(&recovery_dfu, "start",
				  DFU_STATUS_errFIRMWARE, ret);
	}

	return 0;
}

static unsigned int recovery_dfu_poll_timeout(struct dfu_entity *dfu)
{
	return dfu_manifest_poll_interval();
}

void dfu_error_callback(struct dfu_entity *dfu, const char *msg)
{
	if (!recovery_dfu.active)
		return;

	printf("Recovery: DFU error for %s: %s\n", dfu->name, msg);
	dfu_manifest_set_error(DFU_STATUS_errUNKNOWN);
}

void dfu_manifest_step(void)
{
	if (recovery_dfu.active)
		recovery_job_step(&recovery_dfu);
}

enum dfu_manifest_result dfu_manifest_poll(void)
{
	if (recovery_dfu.active) {
		switch (recovery_dfu.phase) {
		case RECOVERY_PHASE_AUTH:
		case RECOVERY_PHASE_DIGEST:
		case RECOVERY_PHASE_UNLOCK:
		case RECOVERY_PHASE_ERASE_STATE:
		case RECOVERY_PHASE_PROGRAM:
		case RECOVERY_PHASE_READBACK:
			return DFU_MANIFEST_BUSY;
		default:
			break;
		}
	}

	if (dfu_manifest_error_pending())
		return DFU_MANIFEST_FAILED;

	if (!recovery_dfu.active)
		return DFU_MANIFEST_IDLE;

	switch (recovery_dfu.phase) {
	case RECOVERY_PHASE_DONE:
		return DFU_MANIFEST_DONE;
	case RECOVERY_PHASE_FAILED:
		return DFU_MANIFEST_FAILED;
	case RECOVERY_PHASE_IDLE:
		return DFU_MANIFEST_IDLE;
	case RECOVERY_PHASE_AUTH:
	case RECOVERY_PHASE_DIGEST:
	case RECOVERY_PHASE_UNLOCK:
	case RECOVERY_PHASE_ERASE_STATE:
	case RECOVERY_PHASE_PROGRAM:
	case RECOVERY_PHASE_READBACK:
		break;
	}

	return DFU_MANIFEST_FAILED;
}

u8 dfu_manifest_status(void)
{
	if (dfu_manifest_error_pending())
		return DFU_STATUS_errUNKNOWN;

	return recovery_dfu.dfu_status ?: DFU_STATUS_errFIRMWARE;
}

unsigned int dfu_manifest_poll_interval(void)
{
	return 250;
}

bool dfu_usb_get_reset(void)
{
	/* Recovery reset is host-controlled after final DFU status is consumed. */
	return !recovery_dfu.active;
}

static int do_verified_recovery_dfu(struct cmd_tbl *cmdtp, int flag, int argc,
				    char *const argv[])
{
	const char *old_alt_info;
	char *saved_alt_info = NULL;
	char alt_info[320];
	ulong controller;
	phys_addr_t load_addr = RECOVERY_DEFAULT_LOAD_ADDR;
	phys_addr_t log_addr;
	void *log_buffers = NULL;
	void *candidate = NULL;
	int ret;
	int i;

	if (argc < 2 || argc > 3)
		return CMD_RET_USAGE;

	controller = hextoul(argv[1], NULL);
	if (argc == 3)
		load_addr = hextoul(argv[2], NULL);

	old_alt_info = env_get("dfu_alt_info");
	if (old_alt_info) {
		saved_alt_info = strdup(old_alt_info);
		if (!saved_alt_info)
			return CMD_RET_FAILURE;
	}

	log_buffers = memalign(ARCH_DMA_MINALIGN, 2 * RECOVERY_FW_LOG_SIZE);
	if (!log_buffers) {
		free(saved_alt_info);
		return CMD_RET_FAILURE;
	}

	memset(log_buffers, 0xff, 2 * RECOVERY_FW_LOG_SIZE);
	for (i = 0; i < 2; i++) {
		ret = snapshot_fw_logs(i, log_buffers +
				       i * RECOVERY_FW_LOG_SIZE);
		if (ret)
			printf("Recovery: SPI 0:%d firmware logs unavailable (%d)\n",
			       i, ret);
	}
	log_addr = map_to_sysmem(log_buffers);

	snprintf(alt_info, sizeof(alt_info),
		 "recovery_cs0 ram %llx %x;recovery_cs1 ram %llx %x;"
		 "recovery_both ram %llx %x;fw_logs_cs0 ram %llx %x;"
		 "fw_logs_cs1 ram %llx %x",
		 (unsigned long long)load_addr, RECOVERY_FIRMWARE_SIZE,
		 (unsigned long long)load_addr, RECOVERY_FIRMWARE_SIZE,
		 (unsigned long long)load_addr, RECOVERY_FIRMWARE_SIZE,
		 (unsigned long long)log_addr, RECOVERY_FW_LOG_SIZE,
		 (unsigned long long)(log_addr + RECOVERY_FW_LOG_SIZE),
		 RECOVERY_FW_LOG_SIZE);

	ret = env_set("dfu_alt_info", alt_info);
	if (ret)
		goto restore_env;

	memset(&recovery_dfu, 0, sizeof(recovery_dfu));
	recovery_dfu.active = true;
	recovery_dfu.chip_select = -1;
	recovery_dfu.phase = RECOVERY_PHASE_IDLE;
	candidate = map_sysmem(load_addr, RECOVERY_FIRMWARE_SIZE);
	if (!candidate) {
		ret = -ENOMEM;
		goto stop;
	}
	recovery_dfu.candidate = candidate;

	ret = dfu_init_env_entities("ram", "0");
	if (ret)
		goto stop;
	/* Only recovery downloads arm a programming job; log targets are uploads. */
	for (i = 0; i < 3; i++) {
		dfu_get_entity(i)->flush_medium = recovery_dfu_flush_medium;
		dfu_get_entity(i)->poll_timeout = recovery_dfu_poll_timeout;
	}

	printf("Recovery: stage exactly %#x bytes into one DFU target\n",
	       RECOVERY_FIRMWARE_SIZE);
	ret = run_usb_dnl_gadget(controller, "usb_dnl_dfu");
	dfu_free_entities();
	if (!ret && recovery_dfu.phase == RECOVERY_PHASE_DONE)
		ret = recovery_dfu.result;
	else if (!ret)
		ret = recovery_dfu.result ?: -ECANCELED;

stop:
	recovery_job_cleanup(&recovery_dfu);
	if (candidate)
		unmap_sysmem(candidate);
	recovery_dfu.active = false;
restore_env:
	if (saved_alt_info) {
		env_set("dfu_alt_info", saved_alt_info);
		free(saved_alt_info);
	} else {
		env_set("dfu_alt_info", NULL);
	}
	free(log_buffers);

	return ret ? CMD_RET_FAILURE : CMD_RET_SUCCESS;
}

static int do_verified_recovery_program(struct cmd_tbl *cmdtp, int flag,
					int argc, char *const argv[])
{
	phys_addr_t load_addr;
	ulong received = RECOVERY_FIRMWARE_SIZE;
	void *candidate;
	int target;
	int ret;

	if (argc < 3 || argc > 4)
		return CMD_RET_USAGE;

	target = parse_recovery_target(argv[1]);
	if (target < 0)
		return CMD_RET_USAGE;

	load_addr = hextoul(argv[2], NULL);
	if (argc == 4)
		received = hextoul(argv[3], NULL);

	/*
	 * Accept the protected firmware prefix directly or the existing 64 MiB
	 * bundle. The persistent tail of a full bundle is intentionally ignored.
	 */
	if (received != RECOVERY_FIRMWARE_SIZE &&
	    received != RECOVERY_FULL_FLASH_SIZE) {
		printf("Recovery: image size must be %#x or %#x bytes\n",
		       RECOVERY_FIRMWARE_SIZE, RECOVERY_FULL_FLASH_SIZE);
		return CMD_RET_FAILURE;
	}

	candidate = map_sysmem(load_addr, RECOVERY_FIRMWARE_SIZE);
	if (!candidate)
		return CMD_RET_FAILURE;

	ret = verify_and_program_candidate(target, candidate);
	unmap_sysmem(candidate);

	return ret ? CMD_RET_FAILURE : CMD_RET_SUCCESS;
}

U_BOOT_CMD(verified_recovery_dfu, 3, 0, do_verified_recovery_dfu,
	   "stage, authenticate, program, and verify an AST2700 recovery image",
	   "<USB controller> [staging address]");

U_BOOT_CMD(verified_recovery_program, 4, 0, do_verified_recovery_program,
	   "authenticate, program, and verify an AST2700 image already in RAM",
	   "<0|1|both> <address> [received size]");
