#pragma once

// Always-visible lifecycle/error events. ERROR_LEVEL uses the default
// IHVDRIVER mask bit, so DriverEntry/Unload remain visible without registry tuning.
#define SVM_EVENT(...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, __VA_ARGS__)

// Verbose diagnostics are disabled by default to keep DebugView readable.
// Define SVM_VERBOSE_LOG in the project preprocessor settings to enable them.
#if defined(SVM_VERBOSE_LOG)
#define SVM_TRACE(...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, __VA_ARGS__)
#else
#define SVM_TRACE(...) ((void)0)
#endif

// Per-CPU construction details are intentionally quiet in normal builds.
// Define SVM_VERBOSE_DETAIL only when investigating one selected CPU.
#if defined(SVM_VERBOSE_DETAIL)
#define SVM_DETAIL(...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, __VA_ARGS__)
#else
#define SVM_DETAIL(...) ((void)0)
#endif
