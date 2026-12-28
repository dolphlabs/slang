/* What sl_sched.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_sched.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_SCHED_H
#define SL_SCHED_H

SL_API void sl_task_stack_init(sl_task *t, void (*entry)(void *), void *arg);

#endif
