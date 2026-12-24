/* libm0recomp: from a ROM and its coverage to a binary.
 *
 * The coverage (<stem>.cov and its companions, as deepeel writes them) is read
 * from `coverage_dir` or from beside the ROM; without it the build walks the
 * code statically.  The library never runs the explorer.
 *
 * A build runs compilers and may set environment variables for its training
 * run: a long-lived caller calls it in a forked child. */
#ifndef M0BOY_BUILD_H
#define M0BOY_BUILD_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct M0BuildRequest {
    const char *rom;            /* required */
    const char *system;         /* NULL: detected from the file */
    const char *target;         /* NULL: "pc" */
    const char *coverage_dir;   /* NULL: <stem>.deepeel beside the ROM */
    const char *out;            /* NULL: <stem>.m0boy beside the ROM */
    unsigned jobs;              /* 0: all cores but one */
    int pgo;                    /* train the binary with the explorer's snapshots */
    const char *const *extra;   /* NULL-terminated m0recomp options, or NULL */
    int coverage_only;          /* GB/NES/PCE: no extra static discovery alongside explorer profiles */
    int scout;                  /* an explorer's fast binary: no window, sound nor HD, reports down M0_SCOUT_FD (Saturn) */
} M0BuildRequest;

typedef struct M0BuildResult {
    char program[4096];         /* the binary built, empty if the target has none to run here */
    char build_dir[4096];       /* its CMake tree (Saturn, GP32) or the project's */
} M0BuildResult;

typedef struct M0BuildInfo {
    char system[32], name[1024], out[4096], coverage_dir[4096];
    int needs_coverage;         /* the system uses coverage and none was found */
} M0BuildInfo;

/* 0 on success; messages go to stderr.  `result` may be NULL. */
int m0recomp_build(const M0BuildRequest *request, M0BuildResult *result);
/* What a build of `request` would work on, without building anything. */
int m0recomp_inspect(const M0BuildRequest *request, M0BuildInfo *info);

#ifdef __cplusplus
}
#endif
#endif
