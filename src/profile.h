#ifndef KRAFT_PROFILE_H
#define KRAFT_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Kraft Configuration Profiles
 * ==========================================
 * Pre-built configurations for common deployment scenarios, providing
 * a unified interface to configure all kraft subsystems.
 *
 * A profile is a DESCRIPTION: nothing in this library reads a kraftConfig.
 * An embedder reads the values it wants and applies them itself.
 *
 *   kraftConfig config = kraftConfigForProfile(KRAFT_PROFILE_PRODUCTION);
 *   kraftConfigSetTiming(&config, 150, 500, 50);  // Override values
 *
 * Profile Selection Guide:
 *   - DEVELOPMENT: Fast timeouts, verbose logging, small buffers
 *   - PRODUCTION: Conservative, safety-first (DEFAULT)
 *   - HIGH_THROUGHPUT: Larger snapshots and buffers
 *   - LOW_LATENCY: Fast heartbeat, small snapshot chunks
 *   - LARGE_CLUSTER: Tuned for 10+ nodes
 *   - MEMORY_CONSTRAINED: Minimal buffer sizes
 */

/* Forward declarations */
struct kraftState;

/* =========================================================================
 * Profile Types
 * ========================================================================= */

/* Configuration profile types for common deployment scenarios */
typedef enum kraftProfile {
    KRAFT_PROFILE_CUSTOM = 0,      /* User-defined configuration */
    KRAFT_PROFILE_DEVELOPMENT,     /* Fast timeouts, verbose, small buffers */
    KRAFT_PROFILE_PRODUCTION,      /* Conservative, safety-first (DEFAULT) */
    KRAFT_PROFILE_HIGH_THROUGHPUT, /* Larger snapshots and buffers */
    KRAFT_PROFILE_LOW_LATENCY,     /* Fast heartbeat, small chunks */
    KRAFT_PROFILE_LARGE_CLUSTER,   /* Tuned for 10+ nodes */
    KRAFT_PROFILE_MEMORY_CONSTRAINED, /* Minimal buffer sizes */
    KRAFT_PROFILE_COUNT               /* Sentinel for iteration */
} kraftProfile;

/* Configuration validation result */
typedef enum kraftConfigValidation {
    KRAFT_CONFIG_VALID = 0,    /* Configuration is valid */
    KRAFT_CONFIG_WARN_TIMING,  /* Timing may cause issues (warning) */
    KRAFT_CONFIG_WARN_BUFFERS, /* Buffer sizes may cause OOM (warning) */
    KRAFT_CONFIG_ERROR_INVALID_TIMING, /* heartbeat >= election timeout (error)
                                        */
    KRAFT_CONFIG_ERROR_INVALID_COUNTS  /* Invalid counts - zero or overflow */
} kraftConfigValidation;

/* Log verbosity level */
typedef enum kraftLogLevel {
    KRAFT_LOG_ERROR = 0,
    KRAFT_LOG_WARN,
    KRAFT_LOG_INFO,
    KRAFT_LOG_DEBUG,
    KRAFT_LOG_TRACE
} kraftLogLevel;

/* =========================================================================
 * Configuration Structures
 * ========================================================================= */

/* Core Raft timing configuration */
typedef struct kraftTimingConfig {
    uint32_t electionTimeoutMinMs; /* Min election timeout (ms) */
    uint32_t electionTimeoutMaxMs; /* Max election timeout (ms) */
    uint32_t heartbeatIntervalMs;  /* Heartbeat interval (ms) */
    uint32_t rpcTimeoutMs;         /* RPC timeout (ms) */
} kraftTimingConfig;

/* Feature enable/disable flags */
typedef struct kraftFeatureConfig {
    bool enablePreVote;            /* Pre-vote protocol (Section 9.6) */
    bool enableLeadershipTransfer; /* Leadership transfer (Section 3.10) */
    bool enableReadIndex;          /* Linearizable reads (Section 6.4) */
    bool enableMetrics;            /* Metrics collection */
    bool enableSnapshots;          /* Automatic snapshots */
} kraftFeatureConfig;

/* Snapshot sizing as a profile states it.  The snapshot manager reads
 * only its chunk size (kraftSnapshotConfig) and takes no snapshot on its
 * own; nothing in this library reads these fields. */
typedef struct kraftProfileSnapshotConfig {
    uint64_t logSizeThresholdBytes;  /* Trigger on log size */
    uint64_t entryCountThreshold;    /* Trigger on entry count */
    uint32_t chunkSizeBytes;         /* Streaming chunk size */
    uint32_t maxConcurrentTransfers; /* Parallel transfer limit */
    uint32_t maxSnapshots;           /* Retention limit */
    bool compactAfterSnapshot;       /* Log compaction policy */
} kraftProfileSnapshotConfig;

/* Buffer pool configuration */
typedef struct kraftProfileBufferPoolConfig {
    uint32_t smallPoolCount;  /* Small buffer count (256B each) */
    uint32_t mediumPoolCount; /* Medium buffer count (4KB each) */
    uint32_t largePoolCount;  /* Large buffer count (64KB each) */
} kraftProfileBufferPoolConfig;

/* Unified configuration structure */
typedef struct kraftConfig {
    kraftProfile profile; /* Active profile (for documentation) */

    /* Core timing */
    kraftTimingConfig timing;

    /* Feature flags */
    kraftFeatureConfig features;

    /* Subsystem configurations */
    kraftProfileSnapshotConfig snapshot;
    kraftProfileBufferPoolConfig bufferPool;

    /* Logging */
    kraftLogLevel logLevel;
} kraftConfig;

/* =========================================================================
 * Default Values
 * ========================================================================= */

/* Timing defaults (Production profile) */
#define KRAFT_PROFILE_DEFAULT_ELECTION_MIN_MS 150
#define KRAFT_PROFILE_DEFAULT_ELECTION_MAX_MS 500
#define KRAFT_PROFILE_DEFAULT_HEARTBEAT_MS 50
#define KRAFT_PROFILE_DEFAULT_RPC_TIMEOUT_MS 100

/* Snapshot defaults */
#define KRAFT_PROFILE_DEFAULT_SNAPSHOT_SIZE (100 * 1024 * 1024) /* 100 MB */
#define KRAFT_PROFILE_DEFAULT_SNAPSHOT_ENTRIES 10000
#define KRAFT_PROFILE_DEFAULT_SNAPSHOT_CHUNK (1024 * 1024) /* 1 MB */
#define KRAFT_PROFILE_DEFAULT_SNAPSHOT_TRANSFERS 3
#define KRAFT_PROFILE_DEFAULT_SNAPSHOT_RETENTION 3

/* Buffer pool defaults */
#define KRAFT_PROFILE_DEFAULT_POOL_SMALL 64
#define KRAFT_PROFILE_DEFAULT_POOL_MEDIUM 32
#define KRAFT_PROFILE_DEFAULT_POOL_LARGE 8

/* =========================================================================
 * API Functions
 * ========================================================================= */

/**
 * Get configuration for a specific profile
 *
 * @param profile The profile type
 * @return Configuration structure initialized for the specified profile
 */
kraftConfig kraftConfigForProfile(kraftProfile profile);

/**
 * Get default configuration (alias for KRAFT_PROFILE_PRODUCTION)
 *
 * @return Configuration structure with production defaults
 */
kraftConfig kraftConfigDefault(void);

/**
 * Get profile name as string (for logging/debugging)
 *
 * @param profile The profile type
 * @return Human-readable profile name
 */
const char *kraftProfileName(kraftProfile profile);

/**
 * Validate configuration for consistency and safety
 *
 * @param config Configuration to validate
 * @param errorMsg Buffer for error message (can be NULL)
 * @param errorMsgLen Length of error message buffer
 * @return Validation result (KRAFT_CONFIG_VALID if OK)
 */
kraftConfigValidation kraftConfigValidate(const kraftConfig *config,
                                          char *errorMsg, size_t errorMsgLen);

/* =========================================================================
 * Override Helpers
 * ========================================================================= */

/**
 * Override timing parameters within a configuration
 */
void kraftConfigSetTiming(kraftConfig *config, uint32_t electionTimeoutMinMs,
                          uint32_t electionTimeoutMaxMs,
                          uint32_t heartbeatIntervalMs);

/**
 * Enable or disable all advanced features
 */
void kraftConfigSetAllFeatures(kraftConfig *config, bool enabled);

/* =========================================================================
 * Statistics
 * ========================================================================= */

typedef struct kraftProfileStats {
    kraftProfile activeProfile;
    uint64_t configAppliedAt; /* Timestamp when config was applied */
    uint32_t overrideCount;   /* Number of values overridden from profile */
} kraftProfileStats;

/**
 * Get profile statistics from state
 */
void kraftProfileGetStats(const struct kraftState *state,
                          kraftProfileStats *stats);

#endif /* KRAFT_PROFILE_H */
