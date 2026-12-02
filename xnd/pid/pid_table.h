/* pid_table.h */
#ifndef VIRTUAL_PID_TABLE_H
#define VIRTUAL_PID_TABLE_H

#include "xnd/xnd.h"
#include "xnd/virtual_id_table.h"
#include <sys/types.h>

__BEGIN_DECLS

extern pid_t _real_pid;
extern pid_t _virt_pid;
extern pid_t _real_ppid;
extern pid_t _virt_ppid;

void pid_table_init_pid_info (void);
void pid_table_postrestart (void);
void pid_table_atfork_prepare (void);
void pid_table_atfork_child (void);
void pid_table_atfork_parent (void);
void pid_table_atfork_failed (void);

__END_DECLS

#endif /* VIRTUAL_PID_TABLE_H */
