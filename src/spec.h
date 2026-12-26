#pragma once

#include <cyllene/cyllene.h>

CylleneSpec *cy_spec_ref(const CylleneSpec *spec);
void cy_spec_unref(gpointer spec);

gboolean cy_spec_command(const CylleneSpec *spec, const char *connection_file,
                         char ***argv, char ***envp, gboolean *by_message,
                         GError **error);
