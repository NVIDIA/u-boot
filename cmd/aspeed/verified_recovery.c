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
#include <u-boot/cptra_ipc.h>
#include <u-boot/crc.h>

#define RECOVERY_FIRMWARE_SIZE		0x03f30000U
#define RECOVERY_FULL_FLASH_SIZE	0x04000000U
#define RECOVERY_DEFAULT_LOAD_ADDR	0x408000000ULL
#define RECOVERY_SPI_BUS		0
#define RECOVERY_SPI_SPEED		20000000
#define RECOVERY_READBACK_CHUNK		SZ_1M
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

struct recovery_dfu_state {
	bool active;
	bool complete;
	bool failed;
	int chip_select;
	u64 received;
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

static int hash_spi_flash(struct spi_flash *flash, u8 digest[48])
{
	struct hash_algo *algo;
	void *ctx;
	u8 *buf;
	u32 offset;
	int ret;

	ret = hash_progressive_lookup_algo("sha384", &algo);
	if (ret)
		return ret;

	ret = algo->hash_init(algo, &ctx);
	if (ret)
		return ret;

	buf = memalign(ARCH_DMA_MINALIGN, RECOVERY_READBACK_CHUNK);
	if (!buf)
		return -ENOMEM;

	for (offset = 0; offset < RECOVERY_FIRMWARE_SIZE;
	     offset += RECOVERY_READBACK_CHUNK) {
		u32 size = min_t(u32, RECOVERY_READBACK_CHUNK,
				 RECOVERY_FIRMWARE_SIZE - offset);
		bool last = offset + size == RECOVERY_FIRMWARE_SIZE;

		ret = spi_flash_read(flash, offset, size, buf);
		if (ret)
			goto out;

		ret = algo->hash_update(algo, ctx, buf, size, last);
		if (ret)
			goto out;

		schedule();
	}

	ret = algo->hash_finish(algo, ctx, digest, 48);
out:
	free(buf);
	return ret;
}

static int erase_recovery_state(int chip_select)
{
	struct spi_flash *flash;
	int ret;

	flash = spi_flash_probe(RECOVERY_SPI_BUS, chip_select,
				RECOVERY_SPI_SPEED, SPI_MODE_0);
	if (!flash) {
		printf("Recovery: failed to probe SPI %d:%d\n",
		       RECOVERY_SPI_BUS, chip_select);
		return -ENODEV;
	}

	if (flash->size < RECOVERY_FULL_FLASH_SIZE) {
		printf("Recovery: SPI flash is too small for persistent storage\n");
		ret = -ENOSPC;
		goto out;
	}

	printf("Recovery: erasing SPI %d:%d debug token and PDS\n",
	       RECOVERY_SPI_BUS, chip_select);
	ret = spi_flash_erase(flash, RECOVERY_DEBUG_TOKEN_OFFSET,
			      RECOVERY_DEBUG_TOKEN_SIZE);
	if (ret)
		goto out;

	ret = spi_flash_erase(flash, RECOVERY_PDS_OFFSET, RECOVERY_PDS_SIZE);
out:
	spi_flash_free(flash);
	return ret;
}

static int unlock_recovery_flash(int chip_select)
{
	struct spi_flash *flash;
	int ret;

	flash = spi_flash_probe(RECOVERY_SPI_BUS, chip_select,
				RECOVERY_SPI_SPEED, SPI_MODE_0);
	if (!flash) {
		printf("Recovery: failed to probe SPI %d:%d\n",
		       RECOVERY_SPI_BUS, chip_select);
		return -ENODEV;
	}

	if (flash->size < RECOVERY_FULL_FLASH_SIZE) {
		printf("Recovery: SPI flash is too small for persistent storage\n");
		ret = -ENOSPC;
		goto out;
	}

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
out:
	spi_flash_free(flash);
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

static int program_candidate(int chip_select, const void *candidate)
{
	struct spi_flash *flash;
	u8 expected[48];
	u8 actual[48];
	int ret;

	ret = recovery_sha384(candidate, RECOVERY_FIRMWARE_SIZE, expected);
	if (ret)
		return ret;

	flash = spi_flash_probe(RECOVERY_SPI_BUS, chip_select,
				RECOVERY_SPI_SPEED, SPI_MODE_0);
	if (!flash) {
		printf("Recovery: failed to probe SPI %d:%d\n",
		       RECOVERY_SPI_BUS, chip_select);
		return -ENODEV;
	}

	if (flash->size < RECOVERY_FIRMWARE_SIZE) {
		printf("Recovery: SPI flash is smaller than firmware region\n");
		ret = -ENOSPC;
		goto out;
	}

	printf("Recovery: updating SPI %d:%d firmware region\n",
	       RECOVERY_SPI_BUS, chip_select);
	ret = spi_flash_update(flash, 0, RECOVERY_FIRMWARE_SIZE, candidate);
	if (ret)
		goto out;

	printf("Recovery: verifying SPI readback\n");
	ret = hash_spi_flash(flash, actual);
	if (ret)
		goto out;

	if (memcmp(expected, actual, sizeof(expected))) {
		printf("Recovery: SPI readback digest mismatch\n");
		ret = -EIO;
		goto out;
	}

	printf("Recovery: SPI %d:%d programming and readback verified\n",
	       RECOVERY_SPI_BUS, chip_select);
out:
	spi_flash_free(flash);
	return ret;
}

static int verify_and_program_candidate(int target, const void *candidate)
{
	int first;
	int last;
	int ret;
	int chip_select;

	/*
	 * Recovery intentionally does not re-lock flash after programming. The
	 * successfully booted image owns restoring write protection once it has
	 * completed its normal initialization.
	 */

	if (target < 0 || target > RECOVERY_TARGET_BOTH)
		return -EINVAL;

	printf("Recovery: authenticating candidate before SPI mutation\n");
	ret = verify_candidate(candidate);
	if (ret)
		return ret;

	/*
	 * Recovery boards are expected to populate both CS0 and CS1. Both devices
	 * are erased below, so fully unlock each flash, where lock control is
	 * supported, before any persistent state is modified. A missing device is
	 * therefore fatal rather than treated as an optional slot. A full-device
	 * request also clears Winbond CMP protection when present.
	 */
	for (chip_select = 0; chip_select <= 1; chip_select++) {
		ret = unlock_recovery_flash(chip_select);
		if (ret)
			return ret;
	}

	/*
	 * Clear recovery-sensitive persistent state on both devices, matching
	 * the legacy UART and USB recovery policy. Other persistent contents,
	 * including firmware logs, remain intact.
	 */
	for (chip_select = 0; chip_select <= 1; chip_select++) {
		ret = erase_recovery_state(chip_select);
		if (ret)
			return ret;
	}

	first = target == RECOVERY_TARGET_BOTH ? 0 : target;
	last = target == RECOVERY_TARGET_BOTH ? 1 : target;
	for (chip_select = first; chip_select <= last; chip_select++) {
		ret = program_candidate(chip_select, candidate);
		if (ret)
			return ret;
	}

	return 0;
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
			recovery_dfu.failed = true;
		}
		return;
	}

	if (strcmp(dfu->name, "recovery_cs0") &&
	    strcmp(dfu->name, "recovery_cs1") &&
	    strcmp(dfu->name, "recovery_both")) {
		recovery_dfu.failed = true;
		return;
	}

	if (recovery_dfu.complete) {
		printf("Recovery: only one image may be transferred per session\n");
		recovery_dfu.failed = true;
	}
}

void dfu_flush_callback(struct dfu_entity *dfu)
{
	if (!recovery_dfu.active)
		return;

	if (!strcmp(dfu->name, "fw_logs_cs0") ||
	    !strcmp(dfu->name, "fw_logs_cs1")) {
		printf("Recovery: firmware log DFU targets are read-only\n");
		recovery_dfu.failed = true;
		return;
	}

	if (recovery_dfu.complete) {
		recovery_dfu.failed = true;
		return;
	}

	recovery_dfu.received = dfu->offset;
	if (!strcmp(dfu->name, "recovery_cs0"))
		recovery_dfu.chip_select = 0;
	else if (!strcmp(dfu->name, "recovery_cs1"))
		recovery_dfu.chip_select = 1;
	else
		recovery_dfu.chip_select = RECOVERY_TARGET_BOTH;
	recovery_dfu.complete = true;
}

void dfu_error_callback(struct dfu_entity *dfu, const char *msg)
{
	if (!recovery_dfu.active)
		return;

	printf("Recovery: DFU error for %s: %s\n", dfu->name, msg);
	recovery_dfu.failed = true;
}

bool dfu_usb_get_reset(void)
{
	/* Verification must complete before a recovery-requested reset. */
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
	void *candidate;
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

	ret = dfu_init_env_entities("ram", "0");
	if (ret)
		goto stop;

	printf("Recovery: stage exactly %#x bytes into one DFU target\n",
	       RECOVERY_FIRMWARE_SIZE);
	ret = run_usb_dnl_gadget(controller, "usb_dnl_dfu");
	dfu_free_entities();
	if (ret)
		goto stop;

	if (recovery_dfu.failed || !recovery_dfu.complete ||
	    recovery_dfu.received != RECOVERY_FIRMWARE_SIZE) {
		printf("Recovery: incomplete DFU image (%#llx of %#x bytes)\n",
		       recovery_dfu.received, RECOVERY_FIRMWARE_SIZE);
		ret = -EINVAL;
		goto stop;
	}

	candidate = map_sysmem(load_addr, RECOVERY_FIRMWARE_SIZE);
	if (!candidate) {
		ret = -ENOMEM;
		goto stop;
	}

	ret = verify_and_program_candidate(recovery_dfu.chip_select,
					   candidate);
	unmap_sysmem(candidate);

stop:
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
