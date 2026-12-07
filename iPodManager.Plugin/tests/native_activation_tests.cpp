#include "../mgs4_ipod_asi.cpp"
#include <cassert>
#include <iostream>

int main()
{
    // Fake patch bytes and real Win32 events only. No MGS4 image or game constructor is executed.
    BYTE *page = static_cast<BYTE *>(VirtualAlloc(nullptr, 0xA00000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    assert(page);
    g_catalog_ready_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    assert(g_catalog_ready_event);
    const BYTE original = 0x41, replacement = 0x42;
    auto reset = [&]() {
        assert(ResetEvent(g_catalog_ready_event));
        page[0] = original;
        g_activation_phase.store(ActivationPhase::PreActivation);
        g_activation_patch_count = 0;
    };
    auto patch = [&]() {
        DefinePatch(g_activation_patches[0], page, &original, &replacement, 1);
        assert(ipod::patching::ApplyCheckedPatches(g_activation_patches, 1) == ipod::patching::Result::Applied);
        g_activation_patch_count = 1;
        g_activation_phase.store(ActivationPhase::PatchedButConstructionBlocked);
    };
    reset();
    assert(!ActivateNativePatchSet(page, kNativeCatalogCapacity));
    g_activation_phase.store(ActivationPhase::ConstructionBlocked);
    assert(!ActivateNativePatchSet(page, kNativeCatalogCapacity));
    assert(page[0] == original && g_activation_patch_count == 0);
    std::cout << "PASS expansion cannot activate without an observed blocked constructor\n";
    ipod::patching::Patch invalid{};
    const BYTE wrong = 0x43;
    DefinePatch(invalid, page, &wrong, &replacement, 1);
    assert(ipod::patching::ApplyCheckedPatches(&invalid, 1) == ipod::patching::Result::Rejected);
    AbortPreConstructionActivation();
    assert(page[0] == original && g_activation_phase.load() == ActivationPhase::FailedBeforeCommit);
    assert(WaitForSingleObject(g_catalog_ready_event, 0) == WAIT_OBJECT_0);
    std::cout << "PASS rejected patch/precondition leaves original storage and releases only stock construction\n";

    reset();
    HANDLE event = g_catalog_ready_event;
    g_catalog_ready_event = nullptr; // constructor-unpack timeout: no gate/patch has been installed
    AbortPreConstructionActivation();
    assert(g_activation_phase.load() == ActivationPhase::FailedBeforeCommit && page[0] == original);
    assert(g_activation_patch_count == 0 && WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    g_catalog_ready_event = event;
    std::cout << "PASS constructor-unpack timeout cannot install or release expanded construction\n";

    reset();
    std::thread constructor([&]() { assert(WaitForCatalogDecision(event, 0) == WAIT_OBJECT_0); });
    for (int i = 0; i < 1000 && InterlockedCompareExchange(&g_catalog_gate_waiters, 0, 0) == 0; ++i) Sleep(1);
    assert(InterlockedCompareExchange(&g_catalog_gate_waiters, 0, 0) == 1);
    assert(!CommitCatalogConstruction());
    assert(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    Sleep(10);
    assert(InterlockedCompareExchange(&g_catalog_gate_waiters, 0, 0) == 1);
    AbortPreConstructionActivation();
    constructor.join();
    assert(page[0] == original);
    std::cout << "PASS unreleased gate does not bypass the failed precondition or caller timeout\n";

    reset();
    patch();
    assert(RollbackActivation());
    assert(page[0] == original && g_activation_patch_count == 0);
    AbortPreConstructionActivation();
    std::cout << "PASS applied patch bytes restored before constructor release\n";

    reset();
    // Exercise all eight existing buffers at capacity, retaining their native alignment and guard pages.
    g_executable_start = page;
    assert(AllocateExpansionStorage());
    BYTE *allocation = g_expansion_allocation;
    static_assert(kNativeCatalogCapacity == 1024 && kStockTrackCount == 73);
    static_assert(sizeof(kExpansionReferences) / sizeof(kExpansionReferences[0]) == 104);
    g_expanded_runtime_records[1023 * kRuntimeRecordSize + kRuntimeRecordSize - 1] = 0x55;
    g_expanded_playback_order[1023] = 1023;
    for (int i = 0; i < 4; ++i) g_expanded_ui_orders[i * 1024 + 1023] = 1023;
    g_expanded_ui_records[1024 * kUiRecordSize - 1] = 0x55;
    g_expanded_sorting_workspace[1024 * kUiRecordSize - 1] = 0x55;
    ClearExpandedMenuLists();
    for (int i = 0; i < 4; ++i) assert(g_expanded_ui_orders[i * 1024 + 1023] == 0);
    std::cout << "PASS eight 1024-capacity buffers and 104 relocation references\n";

    SIZE_T storage_patch_count = 0;
    assert(AddExpansionStoragePatches(storage_patch_count));
    const auto check_rip_operand = [&](DWORD rva, int32_t stock_displacement, const void *target) {
        auto *patches_end = g_activation_patches + storage_patch_count;
        const auto *operand = page + rva + 3;
        const auto *patch = std::find_if(g_activation_patches, patches_end, [&](const auto &candidate) {
            return candidate.address == operand;
        });
        assert(patch != patches_end && patch->length == sizeof(int32_t));
        int32_t expected, replacement;
        memcpy(&expected, patch->expected, sizeof(expected));
        memcpy(&replacement, patch->replacement, sizeof(replacement));
        assert(expected == stock_displacement);
        const auto destination = reinterpret_cast<uintptr_t>(page + rva + 7) + replacement;
        const auto expected_destination = reinterpret_cast<uintptr_t>(target);
        if (destination != expected_destination)
            std::cerr << std::hex << "RVA 0x" << rva << " resolved to 0x" << destination
                      << ", expected 0x" << expected_destination << std::dec << '\n';
        return destination == expected_destination;
    };
    assert(check_rip_operand(0x973775, 0x00d4b3e0, g_expanded_ui_orders + 2 * kNativeCatalogCapacity));
    assert(check_rip_operand(0x97377c, 0x00d4b5d9, g_expanded_ui_orders + 3 * kNativeCatalogCapacity));
    const auto *handoff_operand = page + 0x68d43 + 3;
    assert(std::none_of(g_activation_patches, g_activation_patches + storage_patch_count,
                        [&](const auto &candidate) { return candidate.address == handoff_operand; }));
    std::cout << "PASS shuffle cursor and end relocate together and the handoff operand stays in its detour\n";

    // Instruction RVAs and field offsets verified against the unpacked v1.4.2 capture.
    // Keep these independent of kExpansionReferences and the production stock base.
    constexpr struct { DWORD rva; size_t field_offset; } record_operands[] = {
        {0x68067, 0x230}, {0x681b5, 0},     {0x683ac, 0},    {0x6842b, 0},
        {0x684bc, 0},     {0x6852b, 0},     {0x687a3, 0},    {0x687d6, 0},
        {0x687fa, 0x20},  {0x6880f, 0x124}, {0x6881a, 0x24}, {0x68833, 0x1a4},
        {0x6883a, 0xa4},  {0x68845, 0x1e4}, {0x68856, 0xe4}, {0x6888a, 0x228},
        {0x68aff, 0},     {0x68bb6, 0},     {0x69052, 0x224}, {0x69250, 0},
    };
    size_t wrong_destinations = 0;
    for (const auto &operand : record_operands)
    {
        const auto stock_disp = static_cast<int32_t>(0x16e08e0 + operand.field_offset - (operand.rva + 7));
        if (!check_rip_operand(operand.rva, stock_disp, g_expanded_runtime_records + operand.field_offset))
            ++wrong_destinations;
    }
    assert(wrong_destinations == 0);
    std::cout << "PASS all 20 checked runtime-record operands resolve to the expanded record fields\n";

    constexpr BYTE handoff_entry[] = {0x48, 0x63, 0xc1, 0x4c, 0x8d, 0x15, 0x96, 0x7b, 0x67, 0x01,
                                      0x4c, 0x69, 0xc8, 0x38, 0x02, 0x00, 0x00};
    BYTE *handoff_site = page + 0x68d40;
    memcpy(handoff_site, handoff_entry, sizeof(handoff_entry));
    ipod::patching::Patch handoff{};
    assert(PrepareIdentityHandoffHook(handoff));
    assert(handoff.address == handoff_site && handoff.length == sizeof(handoff_entry));
    assert(memcmp(handoff.expected, handoff_entry, sizeof(handoff_entry)) == 0);
    assert(std::none_of(g_activation_patches, g_activation_patches + storage_patch_count, [&](const auto &candidate) {
        return candidate.address < handoff.address + handoff.length &&
               handoff.address < candidate.address + candidate.length;
    }));
    const BYTE *trampoline = g_identity_handoff_trampoline;
    constexpr BYTE trampoline_start[] = {0x48, 0x63, 0xc1, 0x49, 0xba}; // movsxd rax,ecx; mov r10,imm64
    constexpr BYTE trampoline_tail[] = {0x4c, 0x69, 0xc8, 0x38, 0x02, 0, 0, 0x48, 0xb8};
    assert(memcmp(trampoline, trampoline_start, sizeof(trampoline_start)) == 0);
    assert(memcmp(trampoline + 13, trampoline_tail, sizeof(trampoline_tail)) == 0);
    uintptr_t record_base, continuation;
    memcpy(&record_base, trampoline + 5, sizeof(record_base));
    memcpy(&continuation, trampoline + 22, sizeof(continuation));
    assert(record_base == reinterpret_cast<uintptr_t>(g_expanded_runtime_records));
    assert(continuation == reinterpret_cast<uintptr_t>(page + 0x68d51));
    assert(trampoline[30] == 0xff && trampoline[31] == 0xe0); // jmp rax
    assert(VirtualFree(g_identity_handoff_trampoline, 0, MEM_RELEASE));
    g_identity_handoff_trampoline = nullptr;
    g_real_identity_handoff = nullptr;
    std::cout << "PASS identity handoff loads the expanded record base and resumes at RVA 0x68d51\n";

    patch();
    assert(CommitCatalogConstruction());
    assert(g_activation_phase.load() == ActivationPhase::ConstructionStarted);
    assert(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
    for (ActivationPhase phase : {ActivationPhase::ConstructionStarted, ActivationPhase::ConstructionComplete,
                                  ActivationPhase::RuntimeActive, ActivationPhase::FailedAfterCommit})
    {
        g_activation_phase.store(phase);
        assert(!CanRollbackActivation(phase) && !RollbackActivation());
        AbortPreConstructionActivation();
        assert(page[0] == replacement && g_activation_patch_count == 1 && g_expansion_allocation == allocation);
        assert(ipod::patching::Accessible(allocation, kNativeCatalogCapacity * kRuntimeRecordSize));
    }
    assert(g_expanded_runtime_records[1024 * kRuntimeRecordSize - 1] == 0x55);
    std::cout << "PASS construction timeout/later failure/success states cannot rollback or free committed storage\n";

    reset();
    patch();
    g_catalog_ready_event = nullptr;
    assert(!CommitCatalogConstruction());
    assert(g_activation_phase.load() == ActivationPhase::FailedAfterCommit);
    assert(!RollbackActivation() && page[0] == replacement);
    g_catalog_ready_event = event;
    std::cout << "PASS signal failure remains conservatively committed\n";

    reset();
    patch();
    g_activation_phase.store(ActivationPhase::PatchStateUncertain);
    AbortPreConstructionActivation();
    AbortPreConstructionActivation();
    assert(!RollbackActivation() && page[0] == replacement);
    assert(g_activation_patch_count == 1 && WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    assert(g_expansion_allocation == allocation && ipod::patching::Accessible(allocation, 1));
    std::cout << "PASS uncertain patch recovery retains references/buffers and does not open the gate or retry rollback\n";

    // Test-owned allocations/events are released only after every simulated consumer has stopped.
    assert(CloseHandle(event));
    assert(VirtualFree(allocation, 0, MEM_RELEASE));
    assert(VirtualFree(page, 0, MEM_RELEASE));
    std::cout << "native activation tests passed\n";
}
