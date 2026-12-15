/* Each file's start-up function, which lejit.c:initialize_all_files calls,
   and the eval hook's install and remove, declared here so that every
   definition is checked against its declaration. */

#ifndef LE_INITIALIZE_H
#define LE_INITIALIZE_H

#include "psyco.h"

EXTERNFN void
psyco_processor_init(void); /* x64/iprocessor.c */
EXTERNFN void
le_signals_init(void); /* segments.c */
EXTERNFN void
psyco_compiler_init(void); /* vcompiler.c */
EXTERNFN void
psyco_codegen_init(void); /* codegen.c */
EXTERNFN void
psyco_pycompiler_init(void); /* Python/pycompiler.c */
EXTERNFN void
psyco_frames_init(void); /* Python/frames.c */
EXTERNFN void
le_settings_init(void); /* Python/settings.c */
EXTERNFN void
psyco_bltinmodule_init(void); /* Python/pbltinmodule.c */
EXTERNFN void
psy_object_init(void); /* Objects/pobject.c */
EXTERNFN void
psy_bytesobject_init(void); /* Objects/pbytesobject.c */
EXTERNFN void
psy_weakrefobject_init(void); /* Objects/pweakrefobject.c */
EXTERNFN void
psy_classobject_init(void); /* Objects/pclassobject.c */
EXTERNFN void
psy_descrobject_init(void); /* Objects/pdescrobject.c */
EXTERNFN void
psy_dictobject_init(void); /* Objects/pdictobject.c */
EXTERNFN void
psy_floatobject_init(void); /* Objects/pfloatobject.c */
EXTERNFN void
psy_floatdigits_init(void); /* Objects/pfloatdigits.c */
EXTERNFN void
psy_funcobject_init(void); /* Objects/pfuncobject.c */
EXTERNFN void
psy_iterobject_init(void); /* Objects/piterobject.c */
EXTERNFN void
psy_listobject_init(void); /* Objects/plistobject.c */
EXTERNFN void
psy_longobject_init(void); /* Objects/plongobject.c */
EXTERNFN void
psy_methodobject_init(void); /* Objects/pmethodobject.c */
EXTERNFN void
psy_rangeobject_init(void); /* Objects/prangeobject.c */
EXTERNFN void
psy_setobject_init(void); /* Objects/psetobject.c */
EXTERNFN void
psy_searchobject_init(void); /* Objects/psearch.c */
EXTERNFN void
psy_sliceobject_init(void); /* Objects/psliceobject.c */
EXTERNFN void
psy_excobject_init(void); /* Objects/pexcobject.c */
EXTERNFN void
psy_tupleobject_init(void); /* Objects/ptupleobject.c */
EXTERNFN void
psy_typeobject_init(void); /* Objects/ptypeobject.c */
EXTERNFN void
psy_convert_init(void); /* Objects/pconvert.c */
EXTERNFN void
psy_unicodeobject_init(void); /* Objects/punicodeobject.c */
EXTERNFN void
psy_format_init(void); /* Objects/pformat.c */
EXTERNFN void
psy_strbuild_init(void); /* Objects/pstrbuild.c */
EXTERNFN void
psyco_initmath(void); /* Modules/pmath.c */
EXTERNFN int
le_entry_install(void); /* eval_hook.c */
EXTERNFN int
le_entry_remove(void); /* eval_hook.c */
EXTERNFN void
codemanager_init(void); /* codemanager.c */
EXTERNFN void
psycofunction_init(void); /* psyfunc.c */
#endif                    /* LE_INITIALIZE_H */
