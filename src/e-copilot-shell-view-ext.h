#ifndef E_COPILOT_SHELL_VIEW_EXT_H
#define E_COPILOT_SHELL_VIEW_EXT_H

#include <libedataserver/libedataserver.h>

G_BEGIN_DECLS

#define E_TYPE_COPILOT_SHELL_VIEW_EXT (e_copilot_shell_view_ext_get_type ())
G_DECLARE_FINAL_TYPE (ECopilotShellViewExt, e_copilot_shell_view_ext, E, COPILOT_SHELL_VIEW_EXT, EExtension)

void e_copilot_shell_view_ext_type_register (GTypeModule *type_module);

G_END_DECLS

#endif /* E_COPILOT_SHELL_VIEW_EXT_H */
