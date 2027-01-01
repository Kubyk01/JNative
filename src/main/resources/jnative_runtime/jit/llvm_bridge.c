/* LLVM C API operations for the region JIT. Included by llvm.c. */
static unsigned instruction_count(Value f) {
    unsigned n = 0;
    BLOCKS(block, f) INSTRUCTIONS(i, block) ++n;
    return n;
}

static bool interposable(Value fn) {
    LLVMLinkage linkage = LLVMGetLinkage(fn);
    return linkage == LLVMWeakAnyLinkage || linkage == LLVMLinkOnceAnyLinkage || linkage == LLVMExternalWeakLinkage;
}

static bool indirect(Value call) {
    return !LLVMIsACallBrInst(call) && !LLVMIsAConstant(LLVMGetCalledValue(call)) && !LLVMIsAInlineAsm(LLVMGetCalledValue(call));
}

/* How try and catch of a method start on Windows and ARMv7. What they need later is in memory, and the way back only
   restores registers, so such a method can be copied. */
static bool starts_try(Value call, Value target) {
    const char *name = target ? name_of(target) : "";
#ifdef _WIN64
    if (!strcmp(name, "_setjmp")) return LLVMGetNumArgOperands(call) == 1;    /* C passes the frame, too */
#endif
    return !strcmp(name, "__jnative_setjmp");
}

static bool returns_twice(Value f) {
    unsigned id = LLVMGetEnumAttributeKindForName("returns_twice", 13);
    BLOCKS(block, f) INSTRUCTIONS(i, block) {
        if (!is_call(i)) continue;
        Value target = callee(i);
        if (starts_try(i, target)) continue;
        if ((target && attr(target, "returns_twice")) || LLVMGetCallSiteEnumAttribute(i, LLVMAttributeFunctionIndex, id))
            return true;
    }
    return false;
}

static Value insertion_point(Block block) {
    Value i = LLVMGetFirstInstruction(block);
    while (i && LLVMIsAPHINode(i)) i = LLVMGetNextInstruction(i);
    if (!i || LLVMIsACatchSwitchInst(i)) return NULL;
    if (LLVMIsALandingPadInst(i) || LLVMIsAFuncletPadInst(i)) i = LLVMGetNextInstruction(i);
    return i;
}

static bool literal(Value g) {
    if (!LLVMIsGlobalConstant(g) || !local(g) || LLVMGetUnnamedAddress(g) != LLVMGlobalUnnamedAddr) return false;
    Value init = LLVMGetInitializer(g);
    return init && (LLVMIsAConstantDataSequential(init) || LLVMIsAConstantAggregateZero(init) ||
                    LLVMIsAConstantInt(init) || LLVMIsAConstantFP(init) || LLVMIsAConstantPointerNull(init));
}

static LLVMOpcode opcode(Value v) {
    if (LLVMIsAInstruction(v)) return LLVMGetInstructionOpcode(v);
    if (LLVMIsAConstantExpr(v)) return LLVMGetConstOpcode(v);
    return 0;
}

/* Return the base and the constant byte displacement of a pointer. */
static Value base_of(Value ptr, LLVMTargetDataRef layout, int64_t *offset) {
    uint64_t bytes = 0;
    for (;;) {
        LLVMOpcode op = opcode(ptr);
        if (op == LLVMBitCast || op == LLVMAddrSpaceCast) {
            ptr = LLVMGetOperand(ptr, 0);
            continue;
        }
        if (op != LLVMGetElementPtr) break;
        LLVMTypeRef type = LLVMGetGEPSourceElementType(ptr);
        uint64_t delta = 0;
        for (int i = 1; i < LLVMGetNumOperands(ptr); ++i) {
            Value idx = LLVMGetOperand(ptr, i);
            if (!LLVMIsAConstantInt(idx) || LLVMGetIntTypeWidth(LLVMTypeOf(idx)) > 64) goto done;
            int64_t index = LLVMConstIntGetSExtValue(idx);
            if (i > 1) {
                if (LLVMGetTypeKind(type) == LLVMStructTypeKind) {
                    if (!layout || index < 0 || (uint64_t)index >= LLVMCountStructElementTypes(type)) goto done;
                    delta += LLVMOffsetOfElement(layout, type, index);
                    type = LLVMStructGetTypeAtIndex(type, index);
                    continue;
                }
                type = LLVMGetElementType(type);
            }
            if (index && !layout) goto done;
            if (index) delta += index * LLVMABISizeOfType(layout, type);
        }
        bytes += delta;
        ptr = LLVMGetOperand(ptr, 0);
    }
done:
    *offset = (int64_t)bytes;
    return ptr;
}

static Value strip_casts(Value v) {
    int64_t offset;
    return base_of(v, NULL, &offset);
}

static void transfer_blocks(Value src, Value dst) {
    Block block;
    while ((block = LLVMGetFirstBasicBlock(src))) {
        LLVMRemoveBasicBlockFromParent(block);
        LLVMAppendExistingBasicBlock(dst, block);
    }
}

static void delete_body(Value f) {
    if (LLVMGetFirstBasicBlock(f)) {
        Value discarded = LLVMAddFunction(LLVMGetGlobalParent(f), "", LLVMGlobalGetValueType(f));
        transfer_blocks(f, discarded);
        LLVMDeleteFunction(discarded);
    }
    LLVMSetComdat(f, NULL);
    LLVMSetLinkage(f, LLVMExternalLinkage);
    if (LLVMHasPersonalityFn(f)) LLVMSetPersonalityFn(f, NULL);
}

static void copy_attributes(Builder *b, Value from, Value to) {
    LLVMSetFunctionCallConv(to, LLVMGetFunctionCallConv(from));
    for (int j = -1; j <= (int)LLVMCountParams(from); ++j) {
        unsigned n = LLVMGetAttributeCountAtIndex(from, j);
        if (!n) continue;
        LLVMAttributeRef small[16], *attrs = n <= 16 ? small : alloc_bytes(&b->mem, n * sizeof *attrs);
        LLVMGetAttributesAtIndex(from, j, attrs);
        for (unsigned k = 0; k < n; ++k) LLVMAddAttributeAtIndex(to, j, attrs[k]);
    }
}

static void move_body(Builder *b, Value from, Value to) {
    LLVMSetLinkage(to, LLVMGetLinkage(from));
    LLVMSetVisibility(to, LLVMGetVisibility(from));
    LLVMSetAlignment(to, LLVMGetAlignment(from));
    LLVMSetUnnamedAddress(to, LLVMGetUnnamedAddress(from));
    if (LLVMHasPersonalityFn(from)) LLVMSetPersonalityFn(to, LLVMGetPersonalityFn(from));
    size_t n;
    LLVMValueMetadataEntry *entries = LLVMGlobalCopyAllMetadata(from, &n);
    for (size_t i = 0; i < n; ++i)
        LLVMGlobalSetMetadata(to, LLVMValueMetadataEntriesGetKind(entries, i), LLVMValueMetadataEntriesGetMetadata(entries, i));
    LLVMDisposeValueMetadataEntries(entries);
    for (unsigned i = 0; i < LLVMCountParams(from); ++i) LLVMReplaceAllUsesWith(LLVMGetParam(from, i), LLVMGetParam(to, i));
    transfer_blocks(from, to);
    copy_attributes(b, from, to);
}

static void move_last(Builder *b, Value f) {
    if (!LLVMGetNextFunction(f)) return;
    const char *name = copy_text(&b->mem, name_of(f));
    LLVMSetValueName2(f, "", 0);
    Value last = LLVMAddFunction(b->out, name, LLVMGlobalGetValueType(f));
    LLVMReplaceAllUsesWith(f, last);
    move_body(b, f, last);
    LLVMDeleteFunction(f);
}

static void set_callee(Value call, Value fn) {
    int index = LLVMGetNumOperands(call) - 1;
    if (LLVMGetOperand(call, index) == LLVMGetCalledValue(call)) LLVMSetOperand(call, index, fn);
}

static bool run_passes(Builder *b, Value fn, const char *passes) {
    LLVMErrorRef error = fn ? LLVMRunPassesOnFunction(fn, passes, b->machine, b->options)
                            : LLVMRunPasses(b->out, passes, b->machine, b->options);
    if (!error) return true;
    char *message = LLVMGetErrorMessage(error);
    fail(b, message);
    LLVMDisposeErrorMessage(message);
    return false;
}

static LLVMModuleRef lazy_module(LLVMContextRef ctx, const char *data, size_t size) {
    LLVMMemoryBufferRef input = LLVMCreateMemoryBufferWithMemoryRange(data, size, "unit", false);
    LLVMModuleRef m = NULL;
    if (LLVMGetBitcodeModuleInContext2(ctx, input, &m)) {
        LLVMDisposeMemoryBuffer(input);
        return NULL;
    }
    return m;
}

/* Bodies stay on disk until a function is admitted. */
static bool read_unit(Builder *b, Source *s) {
    const Unit *compact = s->compact;
    LLVMModuleRef m = s->module = lazy_module(b->ctx, compact ? compact->data : s->raw->data,
                                              compact ? compact->size : s->raw->size);
    if (!m) return false;
    LLVMStripModuleDebugInfo(m);
    s->loader = LLVMCreateFunctionPassManagerForModule(m);
    if (!b->r->profile && !b->r->counts && !LLVMGetModuleFlag(b->out, "ProfileSummary", 14)) {
        LLVMMetadataRef summary = LLVMGetModuleFlag(m, "ProfileSummary", 14);
        if (summary) LLVMAddModuleFlag(b->out, LLVMModuleFlagBehaviorError, "ProfileSummary", 14, summary);
    }
    /* link_units() hides everything. What the program knows by name is no part of its callers, though: taken for one, it would
     * come along with each of them, or they would keep the address of its old code. */
    if (compact) FUNCTIONS(f, m)
        if (!local(f) && !LLVMGetIntrinsicID(f) && host->has_function(name_of(f))) LLVMSetVisibility(f, LLVMDefaultVisibility);
    return true;
}

/* Split a guard without changing the order of the fallback, the return value or the unwind target. */
static void branch_weights(Builder *b, Value term, const uint32_t *counts, size_t n) {
    LLVMMetadataRef small[9], *items = n < 9 ? small : alloc_bytes(&b->mem, (n + 1) * sizeof *items);
    items[0] = md_text(b->ctx, "branch_weights");
    for (size_t i = 0; i < n; ++i) items[i + 1] = md_int(b->ctx, 32, counts[i]);
    LLVMSetMetadata(term, b->prof, md_node(b->ctx, items, n + 1));
}

static void change_predecessor(Builder *b, Block target, Block old, Block first, Block second) {
    for (Value phi = LLVMGetFirstInstruction(target), next; phi && LLVMIsAPHINode(phi); phi = next) {
        next = LLVMGetNextInstruction(phi);
        LLVMPositionBuilderBefore(b->ir, phi);
        Value replacement = LLVMBuildPhi(b->ir, LLVMTypeOf(phi), "");
        for (unsigned i = 0; i < LLVMCountIncoming(phi); ++i) {
            Block block = LLVMGetIncomingBlock(phi, i);
            Value value = LLVMGetIncomingValue(phi, i);
            if (block == old && second) LLVMAddIncoming(replacement, &value, &second, 1);
            if (block == old) block = first;
            LLVMAddIncoming(replacement, &value, &block, 1);
        }
        LLVMReplaceAllUsesWith(phi, replacement);
        LLVMInstructionEraseFromParent(phi);
    }
}

static void insert_before(Builder *b, Value i, Value at) {
    LLVMInstructionRemoveFromParent(i);
    LLVMPositionBuilderBefore(b->ir, at);
    LLVMInsertIntoBuilder(b->ir, i);
}

static void split_guard(Builder *b, Value original, Value fast, Value condition, uint32_t hits, uint32_t misses) {
    Block head = LLVMGetInstructionParent(original);
    Value f = LLVMGetBasicBlockParent(head);
    Block yes = LLVMAppendBasicBlockInContext(b->ctx, f, "");
    Block no = LLVMAppendBasicBlockInContext(b->ctx, f, "");
    Block tail = LLVMAppendBasicBlockInContext(b->ctx, f, "");
    LLVMMoveBasicBlockAfter(yes, head);
    LLVMMoveBasicBlockAfter(no, yes);
    LLVMMoveBasicBlockAfter(tail, no);
    bool invoke = LLVMIsAInvokeInst(original);
    if (invoke) {
        Block normal = LLVMGetNormalDest(original), unwind = LLVMGetUnwindDest(original);
        change_predecessor(b, normal, head, tail, NULL);
        change_predecessor(b, unwind, head, yes, no);
        LLVMSetNormalDest(original, tail);
        LLVMSetNormalDest(fast, tail);
        LLVMPositionBuilderAtEnd(b->ir, tail);
        LLVMBuildBr(b->ir, normal);
    } else {
        Value term = LLVMGetBasicBlockTerminator(head);
        for (unsigned i = 0; i < LLVMGetNumSuccessors(term); ++i) {
            Block dest = LLVMGetSuccessor(term, i);
            bool seen = false;
            for (unsigned j = 0; j < i; ++j) if (LLVMGetSuccessor(term, j) == dest) seen = true;
            if (!seen) change_predecessor(b, dest, head, tail, NULL);
        }
        LLVMPositionBuilderAtEnd(b->ir, tail);
        for (Value v = LLVMGetNextInstruction(original), next; v; v = next) {
            next = LLVMGetNextInstruction(v);
            LLVMInstructionRemoveFromParent(v);
            LLVMInsertIntoBuilder(b->ir, v);
        }
    }
    LLVMInstructionRemoveFromParent(original);
    LLVMPositionBuilderAtEnd(b->ir, head);
    Value branch = LLVMBuildCondBr(b->ir, condition, yes, no);
    branch_weights(b, branch, (uint32_t[]){hits, misses}, 2);
    LLVMPositionBuilderAtEnd(b->ir, yes);
    if (LLVMIsAInstruction(fast)) LLVMInsertIntoBuilder(b->ir, fast);
    if (!invoke) LLVMBuildBr(b->ir, tail);
    LLVMPositionBuilderAtEnd(b->ir, no);
    LLVMInsertIntoBuilder(b->ir, original);
    if (!invoke) LLVMBuildBr(b->ir, tail);
    if (LLVMGetTypeKind(LLVMTypeOf(original)) != LLVMVoidTypeKind && LLVMGetFirstUse(original)) {
        LLVMPositionBuilderBefore(b->ir, LLVMGetFirstInstruction(tail));
        Value phi = LLVMBuildPhi(b->ir, LLVMTypeOf(original), "");
        LLVMReplaceAllUsesWith(original, phi);
        LLVMAddIncoming(phi, (Value[]){fast, original}, (Block[]){yes, no}, 2);
    }
}

static Value equal_address(Builder *b, Value ptr, uint64_t address) {
    Value bits = LLVMConstInt(LLVMInt64TypeInContext(b->ctx), address, false);
    return LLVMBuildICmp(b->ir, LLVMIntEQ, ptr, LLVMConstIntToPtr(bits, LLVMTypeOf(ptr)), "");
}

/* The tables may lead straight to new code, so the entry of the function is not what a call finds in them. */
static Value table_target(Builder *b, Value fn) {
    const char *name = name_of(fn);
    size_t size = sizeof JN_SYMBOL_TARGET + strlen(name);
    char *text = alloc_bytes(&b->mem, size);
    snprintf(text, size, "%s%s", JN_SYMBOL_TARGET, name);
    Value g = LLVMGetNamedGlobal(b->out, text);
    if (!g) {
        g = LLVMAddGlobal(b->out, LLVMInt8TypeInContext(b->ctx), text);
        LLVMSetVisibility(g, LLVMHiddenVisibility);
    }
    return g;
}

static Value promote_call(Builder *b, Value call, Value fn, Value receiver, const uint64_t *classes,
                          size_t n, uint32_t hits, uint32_t misses) {
    if (LLVMGetCalledFunctionType(call) != LLVMGlobalGetValueType(fn)
        || LLVMGetInstructionCallConv(call) != LLVMGetFunctionCallConv(fn)
        || LLVMGetOperand(call, LLVMGetNumOperands(call) - 1) != LLVMGetCalledValue(call)) return NULL;
    LLVMPositionBuilderBefore(b->ir, call);
    Value match = n ? equal_address(b, receiver, classes[0])
                    : LLVMBuildICmp(b->ir, LLVMIntEQ, LLVMGetCalledValue(call), table_target(b, fn), "");
    for (size_t i = 1; i < n; ++i) match = LLVMBuildOr(b->ir, match, equal_address(b, receiver, classes[i]), "");
    Value direct = LLVMInstructionClone(call);
    set_callee(direct, fn);
    split_guard(b, call, direct, match, hits, misses);
    return direct;
}
