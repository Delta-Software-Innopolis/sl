#include <limits.h>
#include <stdlib.h>

#include "codegen_internal.h"

bool SLCGByReference(const SLSemType* type) {
    return type->kind == SL_SEM_RECORD || type->kind == SL_SEM_ARRAY;
}

static LLVMTypeRef SLRoutineType(SLCodegenContext* ctx,
                                 const SLSymbol* symbol) {
    const SLRoutineSignature* sig = symbol->signature;
    size_t n = sig->parameter_count;
    if (n > UINT_MAX) {
        SLCGFail(ctx, symbol->span, "too many parameters");
        return NULL;
    }
    LLVMTypeRef* params = n ? calloc(n, sizeof(*params)) : NULL;
    if (n && !params) {
        SLCGFail(ctx, symbol->span, "out of memory lowering signature");
        return NULL;
    }
    for (size_t i = 0; i < n; ++i) {
        const SLSemType* param = sig->parameter_types[i];
        params[i] = SLCGByReference(param)
                        ? LLVMPointerTypeInContext(ctx->llvm, 0)
                        : SLCodegenType(ctx, param, symbol->span);
        if (!params[i]) {
            free(params);
            return NULL;
        }
    }
    LLVMTypeRef ret = SLCodegenType(ctx, sig->return_type, symbol->span);
    LLVMTypeRef fn =
        ret ? LLVMFunctionType(ret, params, (unsigned)n, false) : NULL;
    free(params);
    return fn;
}

static bool SLDeclareGlobal(SLCodegenContext* ctx, const SLSymbol* symbol) {
    if (symbol->kind == SL_SYMBOL_TYPE) return true;
    bool routine = symbol->kind == SL_SYMBOL_ROUTINE;
    LLVMTypeRef type = routine ? SLRoutineType(ctx, symbol)
                               : SLCodegenType(ctx, symbol->type, symbol->span);
    if (!type) return false;
    LLVMValueRef value;
    if (routine)
        value = LLVMAddFunction(ctx->module, "", type);
    else {
        value = LLVMAddGlobal(ctx->module, type, "");
        LLVMSetInitializer(value, LLVMConstNull(type));
    }
    SLSlice name = symbol->name;
    if (name.length == 4 && !memcmp(name.start, "main", 4))
        LLVMSetValueName2(value, "sl.main", 7);
    else
        LLVMSetValueName2(value, name.start, name.length);

    if (routine && !symbol->declaration) {
        for (size_t i = 0; i < symbol->signature->parameter_count; ++i) {
            if (symbol->signature->parameter_types[i]->kind == SL_SEM_BOOLEAN) {
                unsigned kind = LLVMGetEnumAttributeKindForName("zeroext", 7);

                LLVMAddAttributeAtIndex(
                    value, (unsigned)i + 1,
                    LLVMCreateEnumAttribute(ctx->llvm, kind, 0));
            }
        }
    }
    return SLCGBind(ctx, symbol, value);
}

static bool SLHasDefaults(const SLSemType* type) {
    if (type->kind == SL_SEM_ARRAY)
        return SLHasDefaults(type->as.array.element);

    if (type->kind == SL_SEM_RECORD) {
        for (size_t i = 0; i < type->as.record.count; ++i) {
            const SLSemField* field = &type->as.record.fields[i];
            if (field->init || SLHasDefaults(field->type)) return true;
        }
    }
    return false;
}

static bool SLFieldDefaults(SLCodegenContext* ctx, const SLSemType* type,
                            LLVMValueRef address, SLSpan span) {
    LLVMTypeRef lowered = SLCodegenType(ctx, type, span);
    if (!lowered) return false;

    if (type->kind == SL_SEM_ARRAY) {
        LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx->llvm);

        LLVMBasicBlockRef before = LLVMGetInsertBlock(ctx->builder);
        LLVMBasicBlockRef body = SLCGBlock(ctx, "defaults.body");
        LLVMBasicBlockRef end = SLCGBlock(ctx, "defaults.end");

        LLVMBuildBr(ctx->builder, body);
        LLVMPositionBuilderAtEnd(ctx->builder, body);

        LLVMValueRef index = LLVMBuildPhi(ctx->builder, i64, "index");
        LLVMValueRef zero = LLVMConstNull(i64);

        LLVMAddIncoming(index, &zero, &before, 1);
        LLVMValueRef element = SLCGElement(ctx, lowered, address, index);

        if (!SLFieldDefaults(ctx, type->as.array.element, element, span))
            return false;

        LLVMValueRef next = LLVMBuildAdd(ctx->builder, index,
                                         LLVMConstInt(i64, 1, false), "next");
        LLVMBasicBlockRef latch = LLVMGetInsertBlock(ctx->builder);

        LLVMAddIncoming(index, &next, &latch, 1);

        LLVMValueRef length = LLVMConstInt(i64, type->as.array.length, false);
        LLVMValueRef done =
            LLVMBuildICmp(ctx->builder, LLVMIntEQ, next, length, "done");

        LLVMBuildCondBr(ctx->builder, done, end, body);
        LLVMPositionBuilderAtEnd(ctx->builder, end);

    } else {
        for (size_t i = 0; i < type->as.record.count; ++i) {
            const SLSemField* field = &type->as.record.fields[i];
            if (!field->init && !SLHasDefaults(field->type)) continue;

            LLVMValueRef addr = LLVMBuildStructGEP2(
                ctx->builder, lowered, address, (unsigned)i, "field");

            if (field->init) {
                LLVMValueRef v =
                    SLCGConvertedExpr(ctx, field->init, field->type);

                if (!v) return false;

                LLVMBuildStore(ctx->builder, v, addr);
            } else if (!SLFieldDefaults(ctx, field->type, addr, span))
                return false;
        }
    }
    return true;
}

static bool SLInitialize(SLCodegenContext* ctx, const SLDecl* decl,
                         LLVMValueRef address) {
    const SLSemType* type = decl->symbol->type;
    const SLExpr* init = decl->value.var_decl.init;

    if (init) {
        LLVMValueRef v = SLCGConvertedExpr(ctx, init, type);

        if (!v) return false;

        LLVMBuildStore(ctx->builder, v, address);
    } else {
        LLVMTypeRef lowered = SLCodegenType(ctx, type, decl->span);

        if (!lowered) return false;

        LLVMBuildStore(ctx->builder, LLVMConstNull(lowered), address);

        if (SLHasDefaults(type))
            return SLFieldDefaults(ctx, type, address, decl->span);
    }

    return true;
}

bool SLCGLocal(SLCodegenContext* ctx, const SLDecl* decl) {
    if (decl->kind == SL_DECL_TYPE) return true;
    LLVMTypeRef type = SLCodegenType(ctx, decl->symbol->type, decl->span);

    if (!type) return false;

    LLVMValueRef slot = SLCGSlot(ctx, type);

    return SLInitialize(ctx, decl, slot) && SLCGBind(ctx, decl->symbol, slot);
}

static void SLBeginFunction(SLCodegenContext* ctx, LLVMValueRef fn) {
    ctx->current_function = fn;

    LLVMPositionBuilderAtEnd(ctx->builder, SLCGBlock(ctx, "entry"));
}

static bool SLDefineRoutine(SLCodegenContext* ctx, const SLDecl* decl) {
    const SLSymbol* symbol = decl->symbol;
    LLVMValueRef fn = SLCGLookup(ctx, symbol, decl->span);

    if (!fn) return false;

    SLBeginFunction(ctx, fn);
    ctx->return_type = symbol->signature->return_type;
    size_t outer = ctx->binding_count;

    const SLParamArray* params = &decl->value.routine.params;

    for (size_t i = 0; i < params->count; ++i) {
        const SLSymbol* param = params->items[i].symbol;
        LLVMValueRef value = LLVMGetParam(fn, (unsigned)i);
        LLVMValueRef addr = value;

        if (!SLCGByReference(param->type)) {
            addr = SLCGSlot(ctx, LLVMTypeOf(value));
            LLVMBuildStore(ctx->builder, value, addr);
        }

        if (!SLCGBind(ctx, param, addr)) return false;
    }

    if (decl->value.routine.body_kind == SL_ROUTINE_EXPR) {
        if (!SLCGReturn(ctx, decl->value.routine.expr_body)) return false;
    } else {
        if (!SLCGBody(ctx, &decl->value.routine.body)) return false;

        if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(ctx->builder))) {
            if (ctx->return_type->kind == SL_SEM_VOID)
                LLVMBuildRetVoid(ctx->builder);
            else
                LLVMBuildUnreachable(ctx->builder);
        }
    }
    ctx->binding_count = outer;
    return true;
}

static void SLRegisterInitializer(SLCodegenContext* ctx, LLVMValueRef fn) {
    LLVMTypeRef ptr = LLVMPointerTypeInContext(ctx->llvm, 0);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx->llvm);
    LLVMValueRef fields[] = {LLVMConstInt(i32, 65535, false), fn,
                             LLVMConstNull(ptr)};

    LLVMValueRef entry = LLVMConstStructInContext(ctx->llvm, fields, 3, false);
    LLVMValueRef entries = LLVMConstArray2(LLVMTypeOf(entry), &entry, 1);
    LLVMValueRef ctors =
        LLVMAddGlobal(ctx->module, LLVMTypeOf(entries), "llvm.global_ctors");

    LLVMSetLinkage(ctors, LLVMAppendingLinkage);
    LLVMSetInitializer(ctors, entries);
}

static LLVMValueRef SLRuntimeFunction(SLCodegenContext* ctx, const char* name,
                                      LLVMTypeRef result, LLVMTypeRef* params,
                                      unsigned param_count) {
    LLVMTypeRef type = LLVMFunctionType(result, params, param_count, false);
    LLVMValueRef fn = LLVMGetNamedFunction(ctx->module, name);

    if (fn) return LLVMGlobalGetValueType(fn) == type ? fn : NULL;

    return LLVMAddFunction(ctx->module, name, type);
}

static char* SLParamName(const SLDecl* decl, size_t index) {
    if (!decl || decl->kind != SL_DECL_ROUTINE ||
        index >= decl->value.routine.params.count)
        return NULL;

    SLSlice name = decl->value.routine.params.items[index].symbol->name;
    char* copy = malloc(name.length + 1);

    if (copy) {
        memcpy(copy, name.start, name.length);
        copy[name.length] = '\0';
    }
    return copy;
}

static bool SLEntryWrapper(SLCodegenContext* ctx, const SLSymbol* symbol,
                           const SLDecl* decl) {
    const SLRoutineSignature* sig = symbol->signature;
    size_t n = sig->parameter_count;

    if (n > INT_MAX) return SLCGFail(ctx, symbol->span, "too many parameters");

    for (size_t i = 0; i < n; ++i) {
        SLSemTypeKind kind = sig->parameter_types[i]->kind;

        if (kind != SL_SEM_INTEGER && kind != SL_SEM_REAL &&
            kind != SL_SEM_BOOLEAN)
            return SLCGFail(ctx, symbol->span,
                            "only integer, real and boolean parameters can be "
                            "passed from the command line");
    }

    LLVMValueRef fn = SLCGLookup(ctx, symbol, symbol->span);
    if (!fn) return false;

    LLVMTypeRef i1 = LLVMInt1TypeInContext(ctx->llvm);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx->llvm);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx->llvm);
    LLVMTypeRef f64 = LLVMDoubleTypeInContext(ctx->llvm);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(ctx->llvm, 0);
    LLVMTypeRef main_params[] = {i32, ptr};
    LLVMTypeRef main_type = LLVMFunctionType(i32, main_params, 2, false);
    LLVMValueRef main_fn = LLVMAddFunction(ctx->module, "main", main_type);

    SLBeginFunction(ctx, main_fn);

    LLVMValueRef argc = LLVMGetParam(main_fn, 0);
    LLVMValueRef argv = LLVMGetParam(main_fn, 1);

    LLVMTypeRef count_params[] = {i32, i32};
    LLVMValueRef count =
        SLRuntimeFunction(ctx, "sl_rt_arg_count",
                          LLVMVoidTypeInContext(ctx->llvm), count_params, 2);

    if (!count)
        return SLCGFail(ctx, symbol->span,
                        "runtime helper sl_rt_arg_count is redefined");

    LLVMValueRef count_args[] = {argc, LLVMConstInt(i32, n, false)};

    LLVMBuildCall2(ctx->builder, LLVMGlobalGetValueType(count), count,
                   count_args, 2, "");

    LLVMValueRef* args = n ? calloc(n, sizeof(*args)) : NULL;

    if (n && !args) return SLCGFail(ctx, symbol->span, "out of memory");

    LLVMTypeRef parse_params[] = {ptr, ptr, i32};

    for (size_t i = 0; i < n; ++i) {
        LLVMTypeRef value_type;
        const char* parse_name;

        switch (sig->parameter_types[i]->kind) {
            case SL_SEM_INTEGER:
                value_type = i64;
                parse_name = "sl_rt_arg_integer";
                break;
            case SL_SEM_REAL:
                value_type = f64;
                parse_name = "sl_rt_arg_real";
                break;
            default:
                value_type = i1;
                parse_name = "sl_rt_arg_boolean";
                break;
        }

        LLVMValueRef index = LLVMConstInt(i32, i + 1, false);
        LLVMValueRef slot =
            LLVMBuildGEP2(ctx->builder, ptr, argv, &index, 1, "arg.slot");
        LLVMValueRef text = LLVMBuildLoad2(ctx->builder, ptr, slot, "arg.text");

        char* name = SLParamName(decl, i);
        LLVMValueRef name_ptr = LLVMBuildGlobalStringPtr(
            ctx->builder, name ? name : "", "arg.name");
        free(name);

        LLVMValueRef parse =
            SLRuntimeFunction(ctx, parse_name, value_type, parse_params, 3);

        if (!parse) {
            free(args);
            return SLCGFail(ctx, symbol->span,
                            "a runtime argument helper is redefined");
        }

        LLVMValueRef parse_args[] = {text, name_ptr,
                                     LLVMConstInt(i32, i + 1, false)};

        args[i] = LLVMBuildCall2(ctx->builder, LLVMGlobalGetValueType(parse),
                                 parse, parse_args, 3, "arg.value");
    }

    LLVMValueRef result = LLVMBuildCall2(
        ctx->builder, LLVMGlobalGetValueType(fn), fn, args, (unsigned)n, "");

    free(args);

    LLVMValueRef status =
        sig->return_type->kind == SL_SEM_INTEGER
            ? LLVMBuildTrunc(ctx->builder, result, i32, "status")
            : LLVMConstNull(i32);

    LLVMBuildRet(ctx->builder, status);
    return true;
}

static const SLDecl* SLFindRoutineDecl(const SLProgram* program,
                                       const SLSymbol* symbol) {
    for (size_t i = 0; i < program->decls.count; ++i) {
        const SLDecl* decl = program->decls.items[i];

        if (decl->kind == SL_DECL_ROUTINE && decl->symbol == symbol)
            return decl;
    }
    return NULL;
}

static bool SLEntryRoutine(SLCodegenContext* ctx, const SLProgram* program,
                           const SLSemanticState* semantics) {
    const SLSymbolTable* globals = &semantics->global_scope->symbols;
    bool explicit_entry = ctx->options->entry != NULL;
    const SLSymbol* symbol;

    if (explicit_entry) {
        const char* name = ctx->options->entry;

        symbol =
            SLSymbolTableFind(globals, (SLSlice){(char*)name, strlen(name)});

        if (!symbol || symbol->kind != SL_SYMBOL_ROUTINE)
            return SLCGFail(ctx, (SLSpan){0}, "entry routine not found");
    } else {
        symbol = SLSymbolTableFind(globals, (SLSlice){"main", 4});
        if (!symbol) return true;

        if (symbol->kind != SL_SYMBOL_ROUTINE)
            return SLCGFail(ctx, symbol->span, "main must be a routine");

        SLSemTypeKind kind = symbol->signature->return_type->kind;

        if (kind != SL_SEM_VOID && kind != SL_SEM_INTEGER)
            return SLCGFail(ctx, symbol->span,
                            "executable requires routine main with a void or "
                            "integer result");
    }

    const SLDecl* decl = SLFindRoutineDecl(program, symbol);

    return SLEntryWrapper(ctx, symbol, decl);
}

bool SLCGDeclareProgram(SLCodegenContext* ctx, const SLProgram* program,
                        const SLSemanticState* semantics) {
    const SLSymbolTable* globals = &semantics->global_scope->symbols;

    for (size_t i = 0; i < globals->count; ++i)
        if (!SLDeclareGlobal(ctx, globals->items[i])) return false;

    LLVMValueRef init = NULL;

    for (size_t i = 0; i < program->decls.count; ++i) {
        const SLDecl* decl = program->decls.items[i];

        if (decl->kind != SL_DECL_VAR) continue;
        if (!decl->value.var_decl.init && !SLHasDefaults(decl->symbol->type))
            continue;

        if (!init) {
            LLVMTypeRef type = LLVMFunctionType(
                LLVMVoidTypeInContext(ctx->llvm), NULL, 0, false);
            init = LLVMAddFunction(ctx->module, "sl.init", type);
            LLVMSetLinkage(init, LLVMInternalLinkage);

            SLBeginFunction(ctx, init);
        }

        LLVMValueRef addr = SLCGLookup(ctx, decl->symbol, decl->span);
        if (!addr || !SLInitialize(ctx, decl, addr)) return false;
    }

    if (init) {
        LLVMBuildRetVoid(ctx->builder);
        SLRegisterInitializer(ctx, init);
    }

    for (size_t i = 0; i < program->decls.count; ++i) {
        const SLDecl* decl = program->decls.items[i];

        if (decl->kind != SL_DECL_ROUTINE ||
            decl->value.routine.body_kind == SL_ROUTINE_FORWARD)
            continue;

        if (!SLDefineRoutine(ctx, decl)) return false;
    }

    return SLEntryRoutine(ctx, program, semantics);
}
