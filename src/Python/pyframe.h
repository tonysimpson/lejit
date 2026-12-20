/***************************************************************/
/***            The interpreter's internal frames            ***/
/***************************************************************/

#ifndef _PYFRAME_H
#define _PYFRAME_H

#include <Python.h>

#define Py_BUILD_CORE
#include <internal/pycore_ceval.h>
#include <internal/pycore_frame.h>
#include <internal/pycore_instruments.h>
#include <internal/pycore_interp.h>
#include <internal/pycore_interpframe.h>
#undef Py_BUILD_CORE

#endif /* _PYFRAME_H */
