/* Defaults of the escape-room gateway application. */

#ifndef ER_GATEWAY_DEFAULTS_H
#define ER_GATEWAY_DEFAULTS_H

/**
 * The CAN game-master heartbeat is forwarded only while the controller
 * heartbeat is younger than this, so losing the controller ends the game on
 * the CAN nodes. 0 makes the gateway its own game master.
 */
#define ER_GATEWAY_DEFAULT_GM_TIMEOUT_MS 3000u

#endif /* ER_GATEWAY_DEFAULTS_H */
