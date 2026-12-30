#include "cpufreq.hpp"
#include "lock.hpp"
#include <uacpi/uacpi.h>
#include <uacpi/namespace.h>
#include <uacpi/utilities.h>

namespace cpufreq {

namespace {

// Адреси MSR звірені з Linux: arch/x86/include/asm/msr-index.h.
constexpr uint32_t MSR_PERF_STATUS = 0x198, MSR_PERF_CTL = 0x199, MSR_MISC_ENABLE = 0x1A0;
constexpr uint64_t MISC_ENABLE_EIST = 1ull << 16;

// Можливості, про які ОС повідомляє BIOS у _PDC (include/acpi/proc_cap_intel.h):
// керування P-станами через MSR (P_FFH), C1 через HLT, програмна/апаратна координація ядер.
constexpr uint32_t CAP_P_FFH = 0x0001, CAP_C1_HALT = 0x0002, CAP_SMP_C1PT = 0x0008,
                   CAP_SMP_P_SWCOORD = 0x0020, CAP_SMP_P_HWCOORD = 0x0800;

uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t(hi) << 32) | lo;
}
void wrmsr(uint32_t msr, uint64_t v) {
    asm volatile("wrmsr" : : "c"(msr), "a"(uint32_t(v)), "d"(uint32_t(v >> 32)));
}

bool g_available = false;
const char* g_note = "not initialised";
int g_count = 0;
uint32_t g_mhz[kMaxStates], g_control[kMaxStates], g_status[kMaxStates];
int g_limit = 0;            // _PPC: найшвидший дозволений стан
int g_current = -1;
Mode g_mode = Mode::Auto;
uacpi_namespace_node* g_cpus[8];
int g_cpu_count = 0;

void apply(int state) {
    if (!g_available) return;
    if (state < g_limit) state = g_limit;
    if (state >= g_count) state = g_count - 1;
    if (state == g_current) return;
    IrqGuard guard;
    const uint64_t v = rdmsr(MSR_PERF_CTL);
    wrmsr(MSR_PERF_CTL, (v & ~0xFFFFull) | (g_control[state] & 0xFFFF));
    g_current = state;
}

uint64_t pkg_int(uacpi_object_array& a, uacpi_size i) {
    uacpi_u64 v = 0;
    if (i < a.count) uacpi_object_get_integer(a.objects[i], &v);
    return v;
}

void call_pdc(uacpi_namespace_node* cpu) {
    uint32_t buf[3] = {1, 1, CAP_P_FFH | CAP_C1_HALT | CAP_SMP_C1PT | CAP_SMP_P_SWCOORD | CAP_SMP_P_HWCOORD};
    uacpi_data_view view;
    view.bytes = reinterpret_cast<uacpi_u8*>(buf);
    view.length = sizeof(buf);
    uacpi_object* arg = uacpi_object_create_buffer(view);
    if (!arg) return;
    uacpi_object_array args{&arg, 1};
    uacpi_eval(cpu, "_PDC", &args, nullptr);   // на Lenovo це підвантажує таблиці SSDT з _PSS
    uacpi_object_unref(arg);
}

bool read_pss(uacpi_namespace_node* cpu) {
    uacpi_object* obj = nullptr;
    uacpi_object_array states;
    if (uacpi_eval_simple_package(cpu, "_PSS", &obj) != UACPI_STATUS_OK) return false;
    if (uacpi_object_get_package(obj, &states) != UACPI_STATUS_OK) { uacpi_object_unref(obj); return false; }
    g_count = 0;
    for (uacpi_size i = 0; i < states.count && g_count < kMaxStates; ++i) {
        uacpi_object_array s;
        if (uacpi_object_get_package(states.objects[i], &s) != UACPI_STATUS_OK || s.count < 6) continue;
        g_mhz[g_count] = uint32_t(pkg_int(s, 0));
        g_control[g_count] = uint32_t(pkg_int(s, 4));
        g_status[g_count] = uint32_t(pkg_int(s, 5));
        ++g_count;
    }
    uacpi_object_unref(obj);
    return g_count > 0;
}

} // namespace

void init() {
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 7))) { g_note = "CPU has no Enhanced SpeedStep"; return; }   // CPUID.1:ECX.EIST
    if (!(rdmsr(MSR_MISC_ENABLE) & MISC_ENABLE_EIST)) {
        wrmsr(MSR_MISC_ENABLE, rdmsr(MSR_MISC_ENABLE) | MISC_ENABLE_EIST);
        if (!(rdmsr(MSR_MISC_ENABLE) & MISC_ENABLE_EIST)) { g_note = "SpeedStep is disabled by BIOS"; return; }
    }

    // Процесори в ACPI: старі об'єкти "Processor" і нові пристрої ACPI0007.
    uacpi_namespace_for_each_child(uacpi_namespace_root(), [](void*, uacpi_namespace_node* n, uacpi_u32) {
        if (g_cpu_count < 8) g_cpus[g_cpu_count++] = n;
        return UACPI_ITERATION_DECISION_CONTINUE;
    }, nullptr, UACPI_OBJECT_PROCESSOR_BIT, UACPI_MAX_DEPTH_ANY, nullptr);
    uacpi_find_devices("ACPI0007", [](void*, uacpi_namespace_node* n, uacpi_u32) {
        if (g_cpu_count < 8) g_cpus[g_cpu_count++] = n;
        return UACPI_ITERATION_DECISION_CONTINUE;
    }, nullptr);
    if (!g_cpu_count) { g_note = "no processor objects in ACPI"; return; }

    for (int i = 0; i < g_cpu_count; ++i) call_pdc(g_cpus[i]);
    if (!read_pss(g_cpus[0])) { g_note = "BIOS gives no _PSS table"; return; }

    uacpi_u64 ppc = 0;
    if (uacpi_eval_simple_integer(g_cpus[0], "_PPC", &ppc) == UACPI_STATUS_OK && int(ppc) < g_count) g_limit = int(ppc);

    // Який стан зараз — за PERF_STATUS (якщо збігається з таблицею).
    const uint32_t ratio = uint32_t(rdmsr(MSR_PERF_STATUS) >> 8) & 0xFF;
    for (int i = 0; i < g_count; ++i) if (((g_status[i] >> 8) & 0xFF) == ratio) g_current = i;
    g_available = true;
    g_note = "ok";
    apply(g_count - 1);   // старт з найекономнішого; навантаження підніме частоту
}

void tick(unsigned busy) {
    if (!g_available) return;
    switch (g_mode) {
        case Mode::Fast: apply(g_limit); break;
        case Mode::Slow: apply(g_count - 1); break;
        case Mode::Auto:
            if (busy >= 60) apply(g_limit);                                      // робота — одразу на максимум
            else if (busy < 25 && g_current < g_count - 1) apply(g_current + 1); // простій — поступово вниз
            break;
    }
}

uint32_t control_value() { return g_available && g_current >= 0 ? uint32_t(g_control[g_current] & 0xFFFF) : 0; }

void set_mode(Mode m) {
    g_mode = m;
    tick(m == Mode::Fast ? 100 : 0);
}

Info info() {
    Info i{};
    i.available = g_available;
    i.count = g_count;
    for (int k = 0; k < g_count; ++k) i.mhz[k] = g_mhz[k];
    i.current = g_current;
    i.mode = g_mode;
    i.note = g_note;
    return i;
}

uint32_t current_mhz() {
    if (!g_available) return 0;
    // Біти 15:8 — множник частоти (напруга в бітах 7:0 під час переходу може відрізнятися).
    const uint32_t ratio = uint32_t(rdmsr(MSR_PERF_STATUS) >> 8) & 0xFF;
    for (int i = 0; i < g_count; ++i) if (((g_status[i] >> 8) & 0xFF) == ratio) return g_mhz[i];
    return g_current >= 0 ? g_mhz[g_current] : 0;
}

} // namespace cpufreq
