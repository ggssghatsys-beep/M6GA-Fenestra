#ifndef FENESTRA_Z63_CATALOG_H
#define FENESTRA_Z63_CATALOG_H

#include "fenestra_services.h"

/* Caller serializes scans and stops retrying after FX_CLOSE. */
FxResult fx_z63_catalog_scan(uint32_t *el0_count);
FxResult fx_z63_catalog_collect(FxModuleInventory *);
/* 1 once discovery confirmed plugins live in FX_Z63_PLUGIN_FALLBACK_DIR. */
int fx_z63_catalog_uses_fallback(void);
/* Reads one package fully and verifies header, manifest, target, version,
  * capabilities and the whole-package SHA-256 without executing anything.
  * Caller serializes and runs on a normal task with the card mounted.
  * Returns FX_OK when the package could be loaded as-is. */
FxResult fx_z63_catalog_verify(const char *file, uint32_t *bytes, uint8_t digest[32]);
/* Package file that serves a catalog feature, read from the package manifest
 * without executing plugin code. 0 when absent or ambiguous. */
uint32_t fx_z63_catalog_feature_for_file(const char *file);

#endif
