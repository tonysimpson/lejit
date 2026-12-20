#include "../psyfunc.h"
#include "pdescrobject.h"
#include "pstructmember.h"
#include "pmethodobject.h"


static vinfo_t* pmember_get(CompilerState* state, PyMemberDescrObject* descr,
			    vinfo_t* obj, PyTypeObject *type)
{
	/* a meta-implementation for member_get() of descrobject.c.
	   Note that not all parameters are 'vinfo_t*'; only 'obj'
	   is. This is because PsycoObject_GenericGetAttr() gives
	   immediate values for the other two arguments. */

	/* XXX We assume that 'obj' is a valid instance of 'type'. */
	return PsycoMember_GetOne(state, obj, descr->d_member);
}

static vinfo_t* pmethod_get(CompilerState* state, PyMethodDescrObject* descr,
			    vinfo_t* obj, PyTypeObject *type)
{
	/* a meta-implementation for method_get() of descrobject.c.
	   Same remarks as for pmember_get(). */
	return PsycoCFunction_New(state, descr->d_method, obj);
}


INITIALIZATIONFN
void psy_descrobject_init(void)
{
	/* Member descriptors */
	Psyco_DefineMeta(PyMemberDescr_Type.tp_descr_get,
			 pmember_get);

	/* C Method descriptors */
	Psyco_DefineMeta(PyMethodDescr_Type.tp_descr_get,
			 pmethod_get);
}
