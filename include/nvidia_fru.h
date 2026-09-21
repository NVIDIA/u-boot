/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Copyright (c) 2025 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 *
 * NVIDIA FRU Parser - Public API
 *
 * Functions for reading MAC addresses from FRU EEPROM (NVIDIA/Mellanox format)
 */

#ifndef _NVIDIA_FRU_H_
#define _NVIDIA_FRU_H_

/**
 * nvidia_fru_parse - Parse NVIDIA/Mellanox FRU EEPROM data
 *
 * This function discovers the FRU EEPROM via device tree and parses
 * data from the OEM MultiRecord area (Mellanox/NVIDIA IANA).
 * Currently extracts MAC addresses and sets ethNaddr environment
 * variables based on the mac-map property.
 *
 * Device tree requirements:
 *   - A "fru" subnode under an I2C EEPROM node with "compatible = fru-eeprom"
 *   - Optional "mac-map" property to specify which eth interfaces need MACs
 *     Example: mac-map = <0 0 1>; means eth2addr will be set from FRU MAC[0]
 *
 * Future extensible for: serial numbers, part numbers, manufacturing dates, etc.
 *
 * Returns: 0 on success, negative error code on failure
 *   -ENODEV: No FRU node found in device tree
 *   -EINVAL: Invalid FRU data or checksum failure
 *   -EIO: I2C communication error
 *   -ENOMEM: Memory allocation failure
 */
int nvidia_fru_parse(void);

#endif /* _NVIDIA_FRU_H_ */
