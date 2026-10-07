// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (c) 2025 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 *
 * FRU Parser (device tree based)
 *
 * Auto-discovers FRU EEPROM via device tree and parses FRU data.
 * Uses incremental I2C reads to minimize memory footprint.
 *
 * Currently supports:
 *   - MAC addresses from OEM MultiRecord area
 * Future extensible for:
 *   - Serial numbers, part numbers, manufacturing dates, etc.
 */

#include <common.h>
#include <command.h>
#include <env.h>
#include <i2c.h>
#include <linux/errno.h>
#include <malloc.h>
#include <net.h>
#include <string.h>
#include <dm.h>
#include <dm/ofnode.h>
#include <dm/uclass.h>
#include <nvidia_fru.h>

#define MAX_ETH_NUM 6

/* FRU structures (local copy) */
struct __packed nvidia_fru_common_hdr {
	u8 version;
	u8 off_internal;
	u8 off_chassis;
	u8 off_board;
	u8 off_product;
	u8 off_multirec;
	u8 pad;
	u8 crc;
};

struct __packed nvidia_fru_multirec_hdr {
	u8 rec_type; /* Type ID */
	u8 type;     /* Format & End-of-List flag (bit7) */
	u8 len;	     /* Payload length */
	u8 csum;     /* Record checksum (payload) */
	u8 hdr_csum; /* Header checksum */
};

/* Constants */
#define FRU_VER_MASK 0x0F
#define FRU_LEN_MULT 8
#define FRU_TYPE_LAST_LIST 0x80
#define FRU_TYPE_IPMI_OEM_MIN 0xC0
#define FRU_OEM_MACS_OFFSET 4 /* IANA[3] + ver[1] */
/* CONFIG_NVIDIA_FRU_MAX_SIZE is defined via Kconfig (default: 256) */

/* NVIDIA/Mellanox IANA - (MSB: 00 81 19), stored LSB-first: 19 81 00 */
static const u8 MELLANOX_FRU_IANA[3] = { 0x19, 0x81, 0x00 };

/* EEPROM info structure */
struct eeprom_info {
	int bus;
	unsigned int chip_addr;
	unsigned int offset;
	unsigned int addrlen; /* I2C chip address width (1=7bit, 2=10bit) */
	unsigned int offset_len; /* EEPROM internal offset length */
};

/**
 * sum_bytes - Calculate an 8-bit checksum sum
 * @p: Data to sum
 * @len: Number of bytes in @p
 *
 * The accumulator intentionally wraps modulo 256, as required by IPMI FRU
 * checksums.
 *
 * Return: Sum of all bytes modulo 256
 */
static u8 sum_bytes(const u8 *p, size_t len)
{
	u8 s = 0;

	while (len--)
		s += *p++;
	return s;
}

/**
 * validate_common_hdr - Validate an IPMI FRU common header
 * @hdr: Common header to validate
 *
 * Return: 0 on success, or a negative error code
 */
static int validate_common_hdr(const struct nvidia_fru_common_hdr *hdr)
{
	if (!hdr)
		return -EINVAL;
	if ((hdr->version & FRU_VER_MASK) != 0x1)
		return -EINVAL;
	if (sum_bytes((const u8 *)hdr, sizeof(*hdr)) != 0) {
		printf("Common header checksum failed\n");
		if (IS_ENABLED(CONFIG_NVIDIA_FRU_WARN_ON_CORRUPTION))
			printf("Warning: Continuing despite checksum failure\n");
		else
			return -EBADMSG;
	}
	return 0;
}

/**
 * get_eeprom_info_from_dt - Find FRU subnode in device tree
 * @info: Output structure for EEPROM parameters
 *
 * Searches for FRU subnode (compatible = "fru-eeprom") under an EEPROM node
 * Returns: 0 on success, negative error code on failure
 */
static int get_eeprom_info_from_dt(struct eeprom_info *info)
{
	ofnode fru_node, eeprom_node, i2c_node;
	struct udevice *bus_dev;
	u32 reg;
	int ret;

	if (!info)
		return -EINVAL;

	/* Search for FRU subnode with compatible = "fru-eeprom" */
	fru_node = ofnode_by_compatible(ofnode_null(), "fru-eeprom");
	if (!ofnode_valid(fru_node)) {
		printf("FRU EEPROM node not found in device tree\n");
		return -ENODEV;
	}

	/* Get parent EEPROM node */
	eeprom_node = ofnode_get_parent(fru_node);
	if (!ofnode_valid(eeprom_node)) {
		printf("Failed to get parent EEPROM node\n");
		return -ENODEV;
	}

	/* Get I2C chip address from parent EEPROM's reg property */
	ret = ofnode_read_u32(eeprom_node, "reg", &reg);
	if (ret) {
		printf("Failed to read 'reg' property from EEPROM node: %d\n",
		       ret);
		return ret;
	}
	info->chip_addr = reg;

	/* Get I2C bus node (parent of EEPROM) */
	i2c_node = ofnode_get_parent(eeprom_node);
	if (!ofnode_valid(i2c_node)) {
		printf("Failed to get I2C bus node\n");
		return -ENODEV;
	}

	/* Get I2C bus device */
	ret = uclass_get_device_by_ofnode(UCLASS_I2C, i2c_node, &bus_dev);
	if (ret) {
		printf("Failed to get I2C bus device: %d\n", ret);
		return ret;
	}

	/* Get bus number */
	info->bus = dev_seq(bus_dev);

	/* I2C address width is always 1 (7-bit) for standard EEPROMs */
	info->addrlen = 1;

	/* Read FRU data offset from FRU subnode (optional, default 0) */
	ret = ofnode_read_u32(fru_node, "offset", &info->offset);
	if (ret)
		info->offset = 0;

	/* Read EEPROM offset length from FRU subnode (optional, default 1) */
	ret = ofnode_read_u32(fru_node, "eeprom-offset-len", &info->offset_len);
	if (ret)
		info->offset_len = 1;

	return 0;
}

/**
 * find_fru_node - Find FRU node in device tree
 *
 * Searches for "fru-eeprom" compatible node
 * Returns: ofnode if found, invalid ofnode otherwise
 */
static ofnode find_fru_node(void)
{
	ofnode node = ofnode_null();

	node = ofnode_by_compatible(node, "fru-eeprom");
	if (!ofnode_valid(node))
		printf("FRU EEPROM node not found\n");

	return node;
}

/**
 * get_fru_device_from_dt - Find FRU EEPROM I2C device from device tree
 * @dev: Output pointer to I2C device
 * @info: Optional output structure for EEPROM parameters (can be NULL)
 *
 * Searches for "fru-eeprom" compatible node, extracts I2C info,
 * and returns the I2C device.
 * Returns: 0 on success, negative error code on failure
 */
static int get_fru_device_from_dt(struct udevice **dev,
				  struct eeprom_info *info)
{
	struct eeprom_info local_info;
	struct eeprom_info *eeprom_info;
	int ret;

	if (!dev)
		return -EINVAL;

	/* Use provided info struct or local one */
	eeprom_info = info ? info : &local_info;

	/* Get EEPROM info from device tree */
	ret = get_eeprom_info_from_dt(eeprom_info);
	if (ret) {
		printf("Failed to get EEPROM info from device tree: %d\n", ret);
		return ret;
	}

	/* Get I2C device */
	ret = i2c_get_chip_for_busnum(eeprom_info->bus, eeprom_info->chip_addr,
				      eeprom_info->addrlen, dev);
	if (ret) {
		printf("Failed to get I2C device (bus=%d, addr=0x%02x): %d\n",
		       eeprom_info->bus, eeprom_info->chip_addr, ret);
		return ret;
	}

	/* Set EEPROM offset length (1 or 2 bytes) */
	ret = i2c_set_chip_offset_len(*dev, eeprom_info->offset_len);
	if (ret) {
		printf("Failed to set chip offset length to %u: %d\n",
		       eeprom_info->offset_len, ret);
		return ret;
	}

	return 0;
}

/* Forward declaration */
static int process_mellanox_fru_record(u8 *payload_buf,
				       struct nvidia_fru_multirec_hdr *mrec_hdr,
				       int current_map_idx);

/**
 * handle_oem_record - Process an OEM multi-record for MAC extraction
 * @dev: I2C device
 * @eeprom_offset: Base EEPROM offset
 * @mrec_offset: Multi-record offset within EEPROM
 * @mrec_hdr: Multi-record header
 * @current_map_idx: Current MAC map index
 *
 * Return: < 0 on error, 0 if no MAC found, 1 if MAC found and set
 */
static int handle_oem_record(struct udevice *dev, size_t eeprom_offset,
			     size_t mrec_offset,
			     struct nvidia_fru_multirec_hdr *mrec_hdr,
			     int current_map_idx)
{
	u8 *payload_buf;
	size_t payload_offset;
	int ret;

	/* Check if it's an OEM record with enough data */
	if (mrec_hdr->rec_type < FRU_TYPE_IPMI_OEM_MIN ||
	    mrec_hdr->len < FRU_OEM_MACS_OFFSET + ETH_ALEN) {
		return 0; /* Not an OEM record or insufficient data */
	}

	payload_offset = eeprom_offset + mrec_offset + sizeof(*mrec_hdr);

	/* Read full payload once (efficient) */
	payload_buf = malloc(mrec_hdr->len);
	if (!payload_buf) {
		printf("Failed to alloc buffer\n");
		return -ENOMEM;
	}

	ret = dm_i2c_read(dev, payload_offset, payload_buf, mrec_hdr->len);
	if (ret) {
		printf("I2C read payload failed: %d\n", ret);
		free(payload_buf);
		return ret;
	}

	/* Check NVIDIA/Mellanox IANA (first 3 bytes) */
	if (memcmp(payload_buf, MELLANOX_FRU_IANA, 3) == 0) {
		ret = process_mellanox_fru_record(payload_buf, mrec_hdr,
						  current_map_idx);
		if (ret < 0) {
			free(payload_buf);
			return ret; /* Error */
		}
		if (ret > 0) {
			free(payload_buf);
			return 1; /* MAC found and set */
		}
	}

	free(payload_buf);
	return 0; /* No MAC found in this record */
}

/**
 * process_mellanox_fru_record - Process Mellanox FRU record and extract MAC
 * @payload_buf: Pointer to the already-read payload buffer
 * @mrec_hdr: Pointer to the multirec header
 * @current_map_idx: Current eth interface index
 *
 * Validates payload checksum, extracts first MAC address from record,
 * and sets the corresponding environment variable (ethNaddr).
 *
 * Returns: 1 if MAC found and set, 0 if no valid MAC, negative on error
 */
static int process_mellanox_fru_record(u8 *payload_buf,
				       struct nvidia_fru_multirec_hdr *mrec_hdr,
				       int current_map_idx)
{
	char macstr[18];
	char ethname[16];
	char *env_mac;
	u8 mac[ETH_ALEN];
	u8 calc_csum;
	int ret;

	/* Prevent integer underflow */
	if (mrec_hdr->len < FRU_OEM_MACS_OFFSET)
		return -EINVAL;

	/* Calculate payload checksum */
	calc_csum = sum_bytes(payload_buf, mrec_hdr->len);
	calc_csum = ~calc_csum + 1; /* Two's complement */

	if (calc_csum != mrec_hdr->csum) {
		printf("Payload checksum failed: expected 0x%02x, got 0x%02x\n",
		       mrec_hdr->csum, calc_csum);
		if (IS_ENABLED(CONFIG_NVIDIA_FRU_WARN_ON_CORRUPTION))
			printf("Warning: Continuing despite checksum failure\n");
		else
			return -EBADMSG;
	}

	/* Extract first MAC from record */
	memcpy(mac, payload_buf + FRU_OEM_MACS_OFFSET, ETH_ALEN);

	/* Validate MAC address */
	if (!is_valid_ethaddr(mac))
		return 0; /* Skip invalid MAC */

	/* Format ethNaddr name */
	if (current_map_idx == 0)
		sprintf(ethname, "ethaddr");
	else
		sprintf(ethname, "eth%daddr", current_map_idx);

	/* Format MAC address string */
	sprintf(macstr, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1],
		mac[2], mac[3], mac[4], mac[5]);

	/* Set environment variable (force overwrite if exists) */
	env_mac = env_get(ethname);

	if (env_mac && strcmp(env_mac, macstr) == 0) {
		printf("  -> %s already set to %s (no change)\n",
		       ethname, macstr);
	} else {
		ret = env_set_mac_force(ethname, macstr);
		if (ret) {
			printf("  -> ERROR: Failed to set %s: %d\n",
			       ethname, ret);
			return ret;
		}

		if (env_mac)
			printf("  -> Updated %s = %s\n", ethname, macstr);
		else
			printf("  -> Set %s = %s\n", ethname, macstr);
	}

	return 1; /* MAC found and set */
}

/**
 * handle_fru - Parse FRU data from I2C EEPROM
 * @dev: I2C device
 * @eeprom_offset: Offset in EEPROM where FRU data starts
 * @fru_node: Device tree node containing mac-map (optional, can be invalid)
 *
 * Reads FRU incrementally (header-by-header) to minimize RAM usage.
 * Currently extracts: MAC addresses from OEM MultiRecord area.
 * If mac-map is provided, it must contain one cell for each of eth0..eth5.
 * Future: Can be extended to parse other FRU fields.
 *
 * Returns: 0 on success, negative error code on failure
 */
static int handle_fru(struct udevice *dev, unsigned int eeprom_offset,
		      ofnode fru_node)
{
	struct nvidia_fru_common_hdr hdr;
	struct nvidia_fru_multirec_hdr mrec_hdr;
	u32 mac_map[MAX_ETH_NUM];
	int map_len = 0, current_map_idx = 0;
	size_t fru_size = CONFIG_NVIDIA_FRU_MAX_SIZE;
	size_t mrec_offset;
	int ret;

	/* Read mac-map property - same pattern as mac_eeprom.c */
	if (ofnode_valid(fru_node)) {
		size_t sz = MAX_ETH_NUM;

		ret = ofnode_read_u32_array(fru_node, "mac-map", mac_map, sz);
		if (ret == 0)
			map_len = sz;
	}

	/* Step 1: Read and validate FRU common header */
	if (fru_size < sizeof(hdr)) {
		printf("FRU region is too small for the common header\n");
		return -EOVERFLOW;
	}

	ret = dm_i2c_read(dev, eeprom_offset, (u8 *)&hdr, sizeof(hdr));
	if (ret) {
		printf("I2C read common header failed: %d\n", ret);
		return ret;
	}

	ret = validate_common_hdr(&hdr);
	if (ret) {
		printf("Invalid FRU common header (error: %d)\n", ret);
		return ret;
	}

	/* Step 2: Calculate multirec offset */
	if (!hdr.off_multirec) {
		printf("No multirec area\n");
		return 0;
	}

	mrec_offset = (size_t)hdr.off_multirec * FRU_LEN_MULT;

	/* Step 3: For each eth interface in mac-map that needs a MAC */
	do {
		/* Find next eth index where mac_map[idx] == 1 */
		while (current_map_idx < map_len &&
		       mac_map[current_map_idx] != 1)
			current_map_idx++;

		if (current_map_idx >= map_len)
			break; /* No more MACs needed */

		/* Search through multirec area for next available MAC */
		bool mac_found = false;

		while (!mac_found) {
			/* Read multirec header */
			if (mrec_offset > fru_size - sizeof(mrec_hdr)) {
				printf("Multirec header exceeds FRU region\n");
				return -EOVERFLOW;
			}

			ret = dm_i2c_read(dev, eeprom_offset + mrec_offset,
					  (u8 *)&mrec_hdr, sizeof(mrec_hdr));
			if (ret) {
				printf("I2C read multirec header failed: %d\n",
				       ret);
				return ret;
			}

			/* Validate multirec header */
			if (sum_bytes((const u8 *)&mrec_hdr,
				      sizeof(mrec_hdr)) != 0) {
				printf("Multirec header checksum failed\n");
				if (IS_ENABLED(CONFIG_NVIDIA_FRU_WARN_ON_CORRUPTION))
					printf("Warning: Continuing despite checksum failure\n");
				else
					return -EBADMSG;
			}

			if (mrec_hdr.len >
			    fru_size - mrec_offset - sizeof(mrec_hdr)) {
				printf("Multirec payload exceeds FRU region\n");
				return -EOVERFLOW;
			}

			/* Handle OEM record processing */
			ret = handle_oem_record(dev, eeprom_offset, mrec_offset,
						&mrec_hdr, current_map_idx);
			if (ret < 0)
				return ret; /* Error */

			/* Consume the record that was just processed */
			if (mrec_hdr.type & FRU_TYPE_LAST_LIST)
				mrec_offset = 0;
			else
				mrec_offset += sizeof(mrec_hdr) + mrec_hdr.len;

			mac_found = ret > 0;
			if (mac_found || !mrec_offset)
				break;
		}

		if (!mac_found)
			break; /* No more records, exit */

		current_map_idx++;

	} while (current_map_idx < map_len && mrec_offset != 0);

	/* Print warning if any MACs are missing */
	while (current_map_idx < map_len) {
		if (mac_map[current_map_idx] == 1) {
			printf("WARNING: MAC%d missing (FRU ended)\n",
			       current_map_idx);
		}
		current_map_idx++;
	}

	return 0;
}

/**
 * nvidia_fru_parse - Parse NVIDIA/Mellanox FRU EEPROM data
 *
 * This function discovers the FRU EEPROM via device tree and parses
 * data from the OEM MultiRecord area (NVIDIA/Mellanox IANA).
 * Currently extracts MAC addresses and sets ethNaddr environment variables
 * based on the mac-map property. Future extensible for other FRU data.
 *
 * Returns: 0 on success, negative error code on failure
 */
int nvidia_fru_parse(void)
{
	struct eeprom_info info;
	struct udevice *dev;
	ofnode fru_node;
	int ret;

	/* Find FRU node in device tree */
	fru_node = find_fru_node();
	if (!ofnode_valid(fru_node)) {
		printf("No FRU node found in device tree\n");
		return -ENODEV;
	}

	/* Get I2C device from device tree */
	ret = get_fru_device_from_dt(&dev, &info);
	if (ret) {
		printf("Failed to get FRU device from DT: %d\n", ret);
		return ret;
	}

	/* Parse FRU data and set environment variables on the fly */
	ret = handle_fru(dev, info.offset, fru_node);
	if (ret) {
		printf("FRU parse error: %d\n", ret);
		return ret;
	}

	return 0;
}
