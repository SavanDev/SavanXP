/* Visual C++ x86 C exception scopes and termination handlers. */
#include "exception.h"

typedef struct seh_scope {
    int parent;
    seh_funclet filter;
    seh_funclet body;
} seh_scope;

typedef struct crt_seh_frame {
    seh_frame registration;
    const seh_scope *scopes;
    int level;
    DWORD base;
} crt_seh_frame;

__declspec(naked) ULONG_PTR __cdecl seh_call_funclet(seh_funclet code, void *base, void *argument) {
    __asm__("pushl %ebp\n\t"
            "pushl %ebx\n\t"
            "pushl %esi\n\t"
            "pushl %edi\n\t"
            "movl 24(%esp), %ebp\n\t"
            "pushl 28(%esp)\n\t"
            "calll *24(%esp)\n\t"
            "addl $4, %esp\n\t"
            "popl %edi\n\t"
            "popl %esi\n\t"
            "popl %ebx\n\t"
            "popl %ebp\n\t"
            "retl");
}

/* The compiled __except body restores its own ESP and rejoins its function. */
static __declspec(naked) __declspec(noreturn) void __cdecl enter_except(seh_funclet code, void *base) {
    __asm__("movl 8(%esp), %ebp\n\t"
            "jmpl *4(%esp)");
}

static void unwind_scopes(crt_seh_frame *frame, int target) {
    while (frame->level > target) {
        const seh_scope *scope = &frame->scopes[frame->level];
        /* Retire the scope before invoking user code so a new unwind does
         * not call the same termination handler again. */
        if (scope->parent >= frame->level || scope->parent < -1) {
            break;
        }
        frame->level = scope->parent;
        if (scope->filter == NULL) {
            seh_call_funclet(scope->body, &frame->base, NULL);
        }
    }
}

EXCEPTION_DISPOSITION __cdecl _except_handler3(EXCEPTION_RECORD *record, seh_frame *registration,
                                                CONTEXT *context, seh_frame **dispatcher) {
    (void)dispatcher;
    crt_seh_frame *frame = (crt_seh_frame *)registration;
    if (frame->level < 0) {
        return ExceptionContinueSearch;
    }
    if ((record->ExceptionFlags & SEH_UNWIND_FLAGS) != 0) {
        unwind_scopes(frame, -1);
        return ExceptionContinueSearch;
    }

    EXCEPTION_POINTERS pointers = {record, context};
    /* The compiler reads this slot from its filter funclet. */
    EXCEPTION_POINTERS **slot = (EXCEPTION_POINTERS **)((BYTE *)frame - sizeof(void *));
    EXCEPTION_POINTERS *previous = *slot;
    *slot = &pointers;
    for (int level = frame->level; level >= 0;) {
        const seh_scope *scope = &frame->scopes[level];
        if (scope->filter != NULL) {
            const LONG result = (LONG)seh_call_funclet(scope->filter, &frame->base, &pointers);
            if (result == EXCEPTION_CONTINUE_EXECUTION) {
                *slot = previous;
                return ExceptionContinueExecution;
            }
            if (result == EXCEPTION_EXECUTE_HANDLER) {
                RtlUnwind(registration, NULL, NULL, NULL);
                unwind_scopes(frame, level);
                frame->level = scope->parent;
                enter_except(scope->body, &frame->base);
            }
        }
        if (scope->parent >= level) {
            break;
        }
        level = scope->parent;
    }
    *slot = previous;
    return ExceptionContinueSearch;
}

__asm__(".safeseh __except_handler3");

/* ---- SEH4: Visual C++ 2005 and later ------------------------------------------
 *
 * The same scopes as _except_handler3's, with the scope table stored XORed
 * with the image's security cookie and preceded by the offsets of the
 * frame's cookies, which are checked by the image's own function before any
 * of the frame's code runs. The image's _except_handler4 passes its cookie
 * and that function here. The frame's EBP is 16 bytes past the
 * registration, as in SEH3; the outermost level is -2. */

#define EH4_TOPMOST -2
#define EH4_NO_GS_COOKIE 0xfffffffeu

typedef struct eh4_scope_table {
    DWORD gs_cookie_offset;
    DWORD gs_cookie_xor_offset;
    DWORD eh_cookie_offset;
    DWORD eh_cookie_xor_offset;
    seh_scope scopes[];
} eh4_scope_table;

typedef struct eh4_frame {
    seh_frame registration;
    ULONG_PTR encoded_table;
    int level;
    DWORD base;
} eh4_frame;

typedef void(__fastcall *eh4_cookie_check)(ULONG_PTR cookie);

static void eh4_check_cookies(const eh4_scope_table *table, BYTE *base, eh4_cookie_check check) {
    if (table->gs_cookie_offset != EH4_NO_GS_COOKIE) {
        check(*(ULONG_PTR *)(base + table->gs_cookie_offset) ^ (ULONG_PTR)(base + table->gs_cookie_xor_offset));
    }
    check(*(ULONG_PTR *)(base + table->eh_cookie_offset) ^ (ULONG_PTR)(base + table->eh_cookie_xor_offset));
}

/* Runs the termination handlers between the frame's level and target, each
 * retired before it runs, as unwind_scopes does for SEH3. */
static void eh4_unwind_scopes(eh4_frame *frame, const eh4_scope_table *table, int target) {
    while (frame->level != target && frame->level != EH4_TOPMOST) {
        const seh_scope *scope = &table->scopes[frame->level];
        frame->level = scope->parent;
        if (scope->filter == NULL) {
            seh_call_funclet(scope->body, &frame->base, NULL);
        }
    }
}

EXCEPTION_DISPOSITION __cdecl _except_handler4_common(ULONG_PTR *cookie, eh4_cookie_check check,
                                                       EXCEPTION_RECORD *record, seh_frame *registration,
                                                       CONTEXT *context, seh_frame **dispatcher) {
    (void)dispatcher;
    eh4_frame *frame = (eh4_frame *)registration;
    BYTE *base = (BYTE *)&frame->base;
    const eh4_scope_table *table = (const eh4_scope_table *)(frame->encoded_table ^ *cookie);
    eh4_check_cookies(table, base, check);
    if ((record->ExceptionFlags & SEH_UNWIND_FLAGS) != 0) {
        eh4_unwind_scopes(frame, table, EH4_TOPMOST);
        return ExceptionContinueSearch;
    }

    EXCEPTION_POINTERS pointers = {record, context};
    EXCEPTION_POINTERS **slot = (EXCEPTION_POINTERS **)((BYTE *)frame - sizeof(void *));
    *slot = &pointers;
    for (int level = frame->level; level != EH4_TOPMOST;) {
        const seh_scope *scope = &table->scopes[level];
        if (scope->filter != NULL) {
            const LONG result = (LONG)seh_call_funclet(scope->filter, base, NULL);
            if (result < 0) {
                return ExceptionContinueExecution;
            }
            if (result > 0) {
                RtlUnwind(registration, NULL, record, NULL);
                eh4_unwind_scopes(frame, table, level);
                frame->level = scope->parent;
                eh4_check_cookies(table, base, check);
                enter_except(scope->body, base);
            }
        }
        level = scope->parent;
    }
    return ExceptionContinueSearch;
}

int __cdecl _XcptFilter(DWORD code, EXCEPTION_POINTERS *pointers) {
    (void)code;
    (void)pointers;
    return EXCEPTION_CONTINUE_SEARCH;
}
