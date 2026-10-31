#ifndef HQ_PUZZLE_GPIO_INPUT_H
#define HQ_PUZZLE_GPIO_INPUT_H

/**
 * @file hq_puzzle_gpio_input.h
 * @brief Sample puzzle implementation: digital input -> solved.
 *
 * Reference architecture: c4_model/documentation/02-escape-room.md, section 3
 * (the `button_sequence`/`gpio_combo` style puzzle of the class diagram).  This
 * implementation exists to exercise the hq_puzzle API in the unit tests - it is
 * not a product driver: it reads the digital level through an injected
 * callback instead of the HAL, so the test controls the input without any
 * hardware, and the component keeps no dependency on the io or hal layer.
 *
 * Behaviour:
 *
 *  * the puzzle solves itself with #HQ_PUZZLE_SOLVE_PLAYER when
 *    hq_puzzle_gpio_input_sample() observes the configured active level while
 *    the puzzle is #HQ_PUZZLE_STATE_ACTIVE;
 *  * sampling in any other state only counts the sample (diagnostics), it never
 *    changes the state machine;
 *  * `read` exposes `level`, `samples`, `active_level` and `solved`; `write`
 *    accepts `active_level` and is therefore only possible in the safe state
 *    ARMED, like every configuration change of the API.
 *
 * Multiple instances of the type are supported: each instance owns a copy of
 * the type descriptor with its own stable puzzle id.
 */

#include <stdbool.h>
#include <stdint.h>

#include "hq_puzzle.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Puzzle id used when the configuration does not name one. */
#define HQ_PUZZLE_GPIO_INPUT_DEFAULT_ID "gpio-input"

/** Puzzle name used when the configuration does not name one. */
#define HQ_PUZZLE_GPIO_INPUT_DEFAULT_NAME "GPIO digital input"

/**
 * @brief Read the digital level of the input channel.
 *
 * @param[in] context Value of hq_puzzle_gpio_input_config_t::context.
 * @return true for a high/active level, false for low.
 */
typedef bool (*hq_puzzle_gpio_input_level_fn)(void *context);

/** Initialization parameters of one GPIO input puzzle instance. */
typedef struct {
	/**
	 * Stable puzzle id; NULL selects #HQ_PUZZLE_GPIO_INPUT_DEFAULT_ID.
	 * The string must outlive the instance (static storage).
	 */
	const char *id;
	/**
	 * Human readable name; NULL selects #HQ_PUZZLE_GPIO_INPUT_DEFAULT_NAME.
	 * The string must outlive the instance.
	 */
	const char *name;
	/** Digital level source; required. */
	hq_puzzle_gpio_input_level_fn read_level;
	/** Opaque pointer passed to @ref read_level. */
	void *context;
	/** Level that solves the puzzle; false means "active low". */
	bool active_level;
} hq_puzzle_gpio_input_config_t;

/** A digital input puzzle instance. */
typedef struct {
	/** Common traits; must stay the first member. */
	hq_puzzle_t base;
	/** Per instance copy of the type descriptor (own id and name). */
	hq_puzzle_desc_t descriptor;
	/** Digital level source. */
	hq_puzzle_gpio_input_level_fn read_level;
	/** Opaque pointer passed to @ref read_level. */
	void *context;
	/** Level that solves the puzzle. */
	bool active_level;
	/** Number of hq_puzzle_gpio_input_sample() calls. */
	uint32_t samples;
	/** Number of solve requests forwarded to the base. */
	uint32_t solves;
} hq_puzzle_gpio_input_t;

/** Static descriptor of the puzzle type (registered at compile time). */
extern const hq_puzzle_desc_t hq_puzzle_gpio_input_desc;

/**
 * @brief Initialise a GPIO input puzzle instance.
 *
 * Fills the private descriptor copy, initialises the common traits and moves
 * the instance to #HQ_PUZZLE_STATE_INIT: the configuration still has to be
 * applied (hq_puzzle_apply_config() or hq_puzzle_registry_attach()) before the
 * puzzle can be started.
 *
 * @param[out] puzzle Instance to initialise; must not be NULL.
 * @param[in]  config Initialization parameters; must not be NULL and must
 *                    carry a read_level callback.
 * @return #HQ_PUZZLE_OK or #HQ_PUZZLE_ERR_INVALID_ARGUMENT.
 */
hq_puzzle_status_t
hq_puzzle_gpio_input_init(hq_puzzle_gpio_input_t *puzzle,
			  const hq_puzzle_gpio_input_config_t *config);

/** @brief Release the instance (detaches the common traits). */
void hq_puzzle_gpio_input_deinit(hq_puzzle_gpio_input_t *puzzle);

/**
 * @brief Sample the digital input once.
 *
 * Counts the sample and, when the instance is #HQ_PUZZLE_STATE_ACTIVE and the
 * observed level equals the configured active level, solves the puzzle with
 * #HQ_PUZZLE_SOLVE_PLAYER.
 *
 * @return #HQ_PUZZLE_OK when the sample was taken (solved or not),
 *         #HQ_PUZZLE_ERR_NOT_INITIALIZED for an uninitialised instance and an
 *         error when the solve was refused.
 */
hq_puzzle_status_t hq_puzzle_gpio_input_sample(hq_puzzle_gpio_input_t *puzzle);

/** @brief Number of samples taken by hq_puzzle_gpio_input_sample(). */
uint32_t hq_puzzle_gpio_input_samples(const hq_puzzle_gpio_input_t *puzzle);

/** @brief Number of solve requests the instance forwarded to the base. */
uint32_t hq_puzzle_gpio_input_solves(const hq_puzzle_gpio_input_t *puzzle);

#ifdef __cplusplus
}
#endif

#endif /* HQ_PUZZLE_GPIO_INPUT_H */
