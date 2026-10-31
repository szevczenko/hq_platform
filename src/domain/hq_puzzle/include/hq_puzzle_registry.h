#ifndef HQ_PUZZLE_REGISTRY_H
#define HQ_PUZZLE_REGISTRY_H

/**
 * @file hq_puzzle_registry.h
 * @brief Static puzzle list and startup configuration loading.
 *
 * Reference architecture: c4_model/documentation/02-escape-room.md, sections 2
 * ("Zagadki (`Puzzle`)") and 5 ("Konfiguracja zagadek"): the list of puzzles of
 * a product is static in the firmware profile, while the installation
 * configuration (timeouts, attempt limits, fail-safe policy) lives in the
 * persistent storage and is read at startup and validated against that static
 * list.
 *
 * Two lists exist:
 *
 *  * the **static list** - descriptors registered at compile time.  An
 *    implementation "publishes" its descriptor with #HQ_PUZZLE_STATIC_REGISTER,
 *    which emits a constructor that appends the descriptor to the process wide
 *    registry (@ref hq_puzzle_registry_static) before `main()` runs.  No
 *    dynamic allocation, no network, no fieldbus: only constant data and a
 *    fixed-size array;
 *  * a **local registry** - a `hq_puzzle_registry_t` the caller owns, filled
 *    with hq_puzzle_registry_add().  It is what a small image or a unit test
 *    uses when it wants an explicit, isolated list.
 *
 * Startup sequence of a profile:
 *
 * @code
 *   hq_puzzle_registry_t *list = hq_puzzle_registry_static();
 *   hq_puzzle_registry_load(list, &my_store);   // read + validate storage
 *   hq_puzzle_registry_attach(list, "lock-1", &lock1.base);  // per instance
 * @endcode
 *
 * Storage is injected (@ref hq_puzzle_store_t): the domain layer never touches
 * NVS, littlefs or a file by itself.
 */

#include <stdbool.h>
#include <stddef.h>

#include "hq_puzzle.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Maximum number of puzzles in one registry (static or local). */
#define HQ_PUZZLE_REGISTRY_MAX 16

/** Maximum size of a persisted configuration document. */
#define HQ_PUZZLE_CONFIG_DOC_MAX 256

/**
 * @brief Injected configuration storage.
 *
 * Both callbacks are optional; a NULL @ref load means "nothing is persisted"
 * and every puzzle keeps the default configuration.  The store is typically
 * implemented on top of the OSAL file API (POSIX, ESP littlefs) or NVS; the
 * component itself has no storage dependency.
 */
typedef struct {
	/** Opaque context passed to both callbacks. */
	void *context;
	/**
	 * Load the configuration document of a puzzle.
	 *
	 * Must return #HQ_PUZZLE_ERR_NOT_FOUND when nothing is stored for
	 * @p puzzle_id, #HQ_PUZZLE_ERR_STORE on an I/O failure and #HQ_PUZZLE_OK
	 * with the bytes copied into @p buffer and their count in
	 * @p out_length on success.  @p out_length is not required to be
	 * NUL terminated by the callback; the registry terminates the buffer.
	 */
	hq_puzzle_status_t (*load)(void *context, const char *puzzle_id,
				   char *buffer, size_t capacity,
				   size_t *out_length);
	/**
	 * Store the configuration document of a puzzle.
	 *
	 * Returns #HQ_PUZZLE_OK on success, #HQ_PUZZLE_ERR_STORE otherwise.
	 */
	hq_puzzle_status_t (*save)(void *context, const char *puzzle_id,
				   const char *data, size_t length);
} hq_puzzle_store_t;

/** One entry of a registry: the static descriptor plus the loaded state. */
typedef struct {
	/** Static descriptor of the puzzle (never NULL). */
	const hq_puzzle_desc_t *desc;
	/** Instance attached to the entry, or NULL. */
	hq_puzzle_t *instance;
	/** Configuration loaded from the storage (or the defaults). */
	hq_puzzle_config_t config;
	/** True when the entry holds a usable configuration. */
	bool configured;
	/** True when the stored document was rejected (latched fault). */
	bool fault;
} hq_puzzle_entry_t;

/** A registry: a fixed-size list of puzzle entries. */
typedef struct {
	/** Entries of the list. */
	hq_puzzle_entry_t entries[HQ_PUZZLE_REGISTRY_MAX];
	/** Number of used entries. */
	size_t count;
} hq_puzzle_registry_t;

/**
 * @brief Reset a registry to the empty state.
 *
 * Safe on NULL.  Call it once before adding descriptors; a zero-initialised
 * registry (`{0}`) is empty as well, so this is only needed for reuse.
 */
void hq_puzzle_registry_init(hq_puzzle_registry_t *registry);

/**
 * @brief Append a static descriptor to a registry.
 *
 * @param[in,out] registry Registry to extend; must not be NULL.
 * @param[in]     desc     Descriptor; must not be NULL, must carry an id and
 *                         must not already be registered in this registry.
 * @return #HQ_PUZZLE_OK, #HQ_PUZZLE_ERR_INVALID_ARGUMENT,
 *         #HQ_PUZZLE_ERR_DUPLICATE_ID or #HQ_PUZZLE_ERR_FULL.
 */
hq_puzzle_status_t hq_puzzle_registry_add(hq_puzzle_registry_t *registry,
					  const hq_puzzle_desc_t *desc);

/**
 * @brief Read and validate the configuration of every registered puzzle.
 *
 * For every entry the document is read through the injected store:
 *
 *  * nothing stored (`HQ_PUZZLE_ERR_NOT_FOUND`) - the defaults are applied and
 *    the entry is marked configured;
 *  * a valid document - the parsed configuration is stored in the entry;
 *  * an unparsable document or an unknown schema version - the entry is
 *    marked faulted (never silently replaced by defaults, doc section 5.3) and
 *    the call returns #HQ_PUZZLE_ERR_INVALID_CONFIGURATION or
 *    #HQ_PUZZLE_ERR_UNSUPPORTED;
 *  * a store error - the entry stays unconfigured and
 *    #HQ_PUZZLE_ERR_STORE is returned.
 *
 * The call reports the first error it encounters but keeps processing the
 * remaining entries, so one broken puzzle does not hide the state of the
 * others.
 *
 * @param[in,out] registry Registry to load; must not be NULL.
 * @param[in]     store    Storage to read from; NULL means "use defaults".
 */
hq_puzzle_status_t hq_puzzle_registry_load(hq_puzzle_registry_t *registry,
					   const hq_puzzle_store_t *store);

/**
 * @brief Attach an instance to a registry entry and apply its configuration.
 *
 * The instance must have been initialised with the descriptor of the entry
 * (hq_puzzle_init()).  When the entry is configured, its configuration is
 * applied through hq_puzzle_apply_config(); when the stored document was
 * rejected, the instance is forced into #HQ_PUZZLE_STATE_FAULT and
 * #HQ_PUZZLE_ERR_INVALID_CONFIGURATION is returned.
 *
 * @param[in,out] registry    Registry holding the entry; must not be NULL.
 * @param[in]     puzzle_id   Id of the entry; must not be NULL.
 * @param[in,out] instance    Initialised puzzle instance; must not be NULL.
 */
hq_puzzle_status_t hq_puzzle_registry_attach(hq_puzzle_registry_t *registry,
					     const char *puzzle_id,
					     hq_puzzle_t *instance);

/**
 * @brief Persist the configuration of one puzzle.
 *
 * The document is written through the injected store.  When an instance is
 * attached, it must be in the safe state (#HQ_PUZZLE_STATE_ARMED or
 * #HQ_PUZZLE_STATE_INIT): a configuration change in ACTIVE, SOLVED or FAULT is
 * refused with #HQ_PUZZLE_ERR_INVALID_STATE (doc section 3).
 *
 * @param[in,out] registry Registry holding the entry; must not be NULL.
 * @param[in]     store    Storage to write to; must not be NULL and must
 *                         implement `save`.
 * @param[in]     puzzle_id Id of the entry; must not be NULL.
 */
hq_puzzle_status_t hq_puzzle_registry_save(hq_puzzle_registry_t *registry,
					   const hq_puzzle_store_t *store,
					   const char *puzzle_id);

/** @brief Number of entries in @p registry (0 for NULL). */
size_t hq_puzzle_registry_count(const hq_puzzle_registry_t *registry);

/**
 * @brief Entry at @p index of @p registry, or NULL.
 *
 * A NULL registry or an out-of-range index returns NULL.
 */
hq_puzzle_entry_t *hq_puzzle_registry_at(hq_puzzle_registry_t *registry,
					 size_t index);

/** @brief Entry with @p puzzle_id, or NULL when not registered. */
hq_puzzle_entry_t *hq_puzzle_registry_find(hq_puzzle_registry_t *registry,
					   const char *puzzle_id);

/**
 * @brief The process wide list of descriptors registered at compile time.
 *
 * Never NULL.  Filled by the constructors emitted by
 * #HQ_PUZZLE_STATIC_REGISTER, so it is complete before `main()` runs and
 * read-only afterwards.
 */
hq_puzzle_registry_t *hq_puzzle_registry_static(void);

/**
 * @brief Append a descriptor to the static (compile-time) registry.
 *
 * This is the function behind #HQ_PUZZLE_STATIC_REGISTER; a profile that
 * cannot use the constructor attribute may call it explicitly from its
 * initialisation code instead.
 */
hq_puzzle_status_t
hq_puzzle_registry_register_static(const hq_puzzle_desc_t *desc);

/**
 * @brief Publish a descriptor in the static puzzle list at compile time.
 *
 * Emits a constructor, so the descriptor is part of
 * hq_puzzle_registry_static() before `main()` runs.  @p descriptor must be an
 * identifier naming a `const hq_puzzle_desc_t` object:
 *
 * @code
 *   const hq_puzzle_desc_t hq_puzzle_gpio_input_desc = { ... };
 *   HQ_PUZZLE_STATIC_REGISTER(hq_puzzle_gpio_input_desc);
 * @endcode
 */
#if defined(__GNUC__) || defined(__clang__)
#define HQ_PUZZLE_STATIC_REGISTER(descriptor)                            \
	static void hq_puzzle_static_register_##descriptor(void)         \
		__attribute__((constructor));                            \
	static void hq_puzzle_static_register_##descriptor(void)         \
	{                                                                \
		(void)hq_puzzle_registry_register_static(&(descriptor)); \
	}
#else
/*
 * Without the constructor attribute a compile-time registration is impossible:
 * fail at compile time instead of silently building an empty puzzle list.
 */
#define HQ_PUZZLE_STATIC_REGISTER(descriptor) \
	typedef char                          \
		hq_puzzle_static_register_requires_constructor_attribute[-1]
#endif

#ifdef __cplusplus
}
#endif

#endif /* HQ_PUZZLE_REGISTRY_H */
