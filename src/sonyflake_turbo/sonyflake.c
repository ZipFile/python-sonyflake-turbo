#include <Python.h>
#include <pythread.h>
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#if !__STDC_NO_THREADS__
#include <threads.h>
#endif

#include "sonyflake.h"
#include "machine_ids.h"

struct sonyflake_state {
#ifndef Py_TARGET_ABI3T
	PyObject_HEAD
#endif
	PyThread_type_lock lock;

	struct timespec start_time;
	sonyflake_time elapsed_time;
	uint32_t combined_sequence;
	uint16_t *machine_ids;
	Py_ssize_t machine_ids_len;
	_Atomic(PyObject *) repr;
};

static inline struct sonyflake_state *sonyflake_data(PyObject *obj) {
#ifdef Py_TARGET_ABI3T
	return PyObject_GetTypeData(obj, Py_TYPE(obj));
#else
	return (struct sonyflake_state *) obj;
#endif
}

uint64_t compose(const struct sonyflake_state *self) {
	uint64_t machine_id = self->machine_ids[self->combined_sequence >> SONYFLAKE_SEQUENCE_BITS];
	uint64_t sequence = self->combined_sequence & SONYFLAKE_SEQUENCE_MAX;

	return (self->elapsed_time << SONYFLAKE_TIME_OFFSET) | (machine_id << SONYFLAKE_MACHINE_ID_OFFSET) | sequence;
}

bool incr_combined_sequence(struct sonyflake_state *self) {
	self->combined_sequence = (self->combined_sequence + 1) % (self->machine_ids_len * (1 << SONYFLAKE_SEQUENCE_BITS));

	return self->combined_sequence == 0;
}

static inline void get_relative_current_time(struct sonyflake_state *self, struct timespec *now, struct timespec *sf_now) {
	timespec_get(now, TIME_UTC);
	*sf_now = *now;
	sub_diff(sf_now, &self->start_time);
}

static int parse_machine_ids(PyObject *obj, uint16_t **out_ids, Py_ssize_t *out_size) {
	Py_ssize_t size = PyTuple_Size(obj);

	if (size < 0) {
		return -1;
	}

	if (size < 1) {
		PyErr_SetString(PyExc_ValueError, "At least one machine ID must be provided");
		return -1;
	}

	if (size > 65536) {
		PyErr_SetString(PyExc_ValueError, "Too many machine IDs, maximum is 65536");
		return -1;
	}

	uint16_t *ids = PyMem_Malloc(size * sizeof(uint16_t));

	if (ids == NULL) {
		PyErr_NoMemory();
		return -1;
	}

	for (Py_ssize_t i = 0; i < size; i++) {
		PyObject *item = PyTuple_GetItem(obj, i);

		if (item == NULL) {
			goto err;
		}

		if (!PyLong_Check(item)) {
			PyErr_SetString(PyExc_TypeError, "Machine IDs must be integers");
			goto err;
		}

		long id = PyLong_AsLong(item);

		if (id == -1 && PyErr_Occurred()) {
			goto err;
		}

		if (id < 0 || id > SONYFLAKE_MACHINE_ID_MAX) {
			PyErr_SetString(PyExc_ValueError, "Machine IDs must be in range [0, 65535]");
			goto err;
		}

		ids[i] = (uint16_t) id;
	}

	sort_machine_ids(ids, size);

	if (has_machine_id_dupes(ids, size)) {
		PyErr_SetString(PyExc_ValueError, "Duplicate machine IDs are not allowed");
		goto err;
	}

	*out_ids = ids;
	*out_size = size;

	return 0;

err:
	PyMem_Free(ids);

	return -1;
}

static int parse_start_time(PyObject *obj, struct timespec *out) {
	if (obj == NULL || obj == Py_None) {
		out->tv_sec = SONYFLAKE_EPOCH;
		out->tv_nsec = 0;

		return 0;
	}

	if (!PyLong_Check(obj)) {
		PyErr_SetString(PyExc_TypeError, "start_time must be an integer");
		return -1;
	}

	struct timespec now;
	long long start_time = PyLong_AsLongLong(obj);

	if (start_time == -1 && PyErr_Occurred()) {
		return -1;
	}

	timespec_get(&now, TIME_UTC);

	if (start_time >= now.tv_sec) {
		PyErr_SetString(PyExc_ValueError, "start_time must be in the past");
		return -1;
	}

	out->tv_sec = start_time;
	out->tv_nsec = 0;

	return 0;
}

static PyObject *sonyflake_repr_str(
	const struct timespec *start_time,
	const uint16_t *machine_ids,
	Py_ssize_t machine_ids_len
) {
	PyObject *s, *args_list = PyList_New(machine_ids_len + 1);

	if (!args_list) {
		return NULL;
	}

	s = PyUnicode_FromFormat("start_time=%ld", (long) start_time->tv_sec);

	if (!s) {
		Py_DECREF(args_list);
		return NULL;
	}

	PyList_SetItem(args_list, machine_ids_len, s);

	for (Py_ssize_t i = 0; i < machine_ids_len; i++) {
		s = PyUnicode_FromFormat("%u", (unsigned) machine_ids[i]);

		if (!s) {
			Py_DECREF(args_list);
			return NULL;
		}

		PyList_SetItem(args_list, i, s);
	}

	s = PyUnicode_FromString(", ");

	if (!s) {
		Py_DECREF(args_list);
		return NULL;
	}

	PyObject *args_str = PyUnicode_Join(s, args_list);

	Py_DECREF(args_list);
	Py_DECREF(s);

	if (!args_str) {
		return NULL;
	}

	s = PyUnicode_FromFormat("SonyFlake(%U)", args_str);

	Py_DECREF(args_str);

	return s;
}

static PyObject *sonyflake_new(PyTypeObject *type, PyObject *Py_UNUSED(args), PyObject *Py_UNUSED(kwargs)) {
	allocfunc tp_alloc = PyType_GetSlot(type, Py_tp_alloc);

	assert(tp_alloc != NULL);

	PyObject *self = tp_alloc(type, 0);

	if (!self) {
		return NULL;
	}

	struct sonyflake_state *state = sonyflake_data(self);
	state->lock = NULL;
	state->start_time = default_start_time;
	state->elapsed_time = 0;
	state->combined_sequence = 0;
	state->machine_ids = NULL;
	state->machine_ids_len = 0;
	atomic_init(&state->repr, NULL);

	PyThread_type_lock lock = PyThread_allocate_lock();

	if (!lock) {
		Py_DECREF(self);
		return PyErr_NoMemory();
	}

	state->lock = lock;

	return self;
}

static int sonyflake_init(PyObject *self, PyObject *args, PyObject *kwargs) {
	struct sonyflake_state *state = sonyflake_data(self);

	uint16_t *machine_ids = NULL;
	Py_ssize_t machine_ids_len = 0;
	struct timespec start_time = default_start_time;
	PyObject *repr = NULL;

	if (parse_machine_ids(args, &machine_ids, &machine_ids_len)) {
		goto err;
	};

	if (kwargs != NULL) {
		PyObject *start_time_obj = PyDict_GetItemString(kwargs, "start_time");

		if (parse_start_time(start_time_obj, &start_time)) {
			goto err;
		}
	}

	repr = sonyflake_repr_str(&start_time, machine_ids, machine_ids_len);

	if (!repr) {
		goto err;
	}

	PyThread_acquire_lock(state->lock, 1);

	if (state->machine_ids != NULL) {
		PyThread_release_lock(state->lock);
		PyMem_Free(machine_ids);
		Py_DECREF(repr);
		PyErr_SetString(PyExc_RuntimeError, "already initialized");
		return -1;
	}

	state->machine_ids = machine_ids;
	state->machine_ids_len = machine_ids_len;
	state->start_time = start_time;
	atomic_store_explicit(&state->repr, repr, memory_order_release);

	PyThread_release_lock(state->lock);

	return 0;

err:
	if (machine_ids) {
		PyMem_Free(machine_ids);
	}

	Py_XDECREF(repr);

	return -1;
}

static void sonyflake_dealloc(PyObject *self) {
	PyTypeObject *tp = Py_TYPE(self);
	struct sonyflake_state *state = sonyflake_data(self);

	if (state) {
		if (state->lock) {
			PyThread_free_lock(state->lock);
		}

		if (state->machine_ids) {
			PyMem_Free(state->machine_ids);
		}

		Py_XDECREF(atomic_load_explicit(&state->repr, memory_order_relaxed));
	}

	freefunc tp_free = PyType_GetSlot(tp, Py_tp_free);

	assert(tp_free != NULL);

	tp_free(self);
	Py_DECREF(tp);
}

static PyObject *sonyflake_sleep(PyObject *obj, struct sonyflake_next_sleep_info *sleep_info) {
	struct timespec duration, now = sleep_info->now;
	int ret = 0;

	for (;;) {
		duration = sleep_info->future;
		sub_diff(&duration, &now);

		if (duration.tv_sec == 0 && duration.tv_nsec == 0) {
			return obj;
		}

		Py_BEGIN_ALLOW_THREADS;
#if __STDC_NO_THREADS__
		ret = nanosleep(&duration, NULL);
#else
		ret = thrd_sleep(&duration, NULL);
#endif
		Py_END_ALLOW_THREADS;

		if (ret == 0) {
			return obj;
		}

#if __STDC_NO_THREADS__ // nanosleep
		if (ret < 0 && errno == EINTR) {
#else
		if (ret == -1) {
#endif
			if (PyErr_CheckSignals()) {
				goto err;
			} else {
				timespec_get(&now, TIME_UTC);
				continue;
			}
		}

		break;
	}

	PyErr_SetFromErrno(PyExc_OSError);
err:
	Py_DECREF(obj);
	return NULL;
}

PyObject *sonyflake_next(struct sonyflake_state *self, struct sonyflake_next_sleep_info *sleep_info) {
	struct timespec now, sf_now;
	sonyflake_time current;
	uint64_t sonyflake_id;

	PyThread_acquire_lock(self->lock, 1);

	if (self->machine_ids == NULL) {
		PyThread_release_lock(self->lock);
		PyErr_SetString(PyExc_RuntimeError, "not initialized");
		return NULL;
	}

	get_relative_current_time(self, &now, &sf_now);

	sleep_info->now = now;
	sleep_info->future = now;

	current = to_sonyflake_time(&sf_now);

	if (self->elapsed_time < current) {
		self->elapsed_time = current;
		self->combined_sequence = 0;
	} else if (incr_combined_sequence(self)) {
		self->elapsed_time++;

		from_sonyflake_time(&self->start_time, self->elapsed_time, &sleep_info->future);
	}

	sonyflake_id = compose(self);

	PyThread_release_lock(self->lock);

	return PyLong_FromUnsignedLongLong(sonyflake_id);
}

PyObject *sonyflake_next_n(struct sonyflake_state *self, Py_ssize_t n, struct sonyflake_next_sleep_info *sleep_info) {
	if (n < 1) {
		sleep_info->now.tv_sec = 0;
		sleep_info->now.tv_nsec = 0;
		sleep_info->future.tv_sec = 0;
		sleep_info->future.tv_nsec = 0;
		return PyList_New(0);
	}

	struct timespec now, sf_now;
	sonyflake_time current;

	PyThread_acquire_lock(self->lock, 1);

	if (self->machine_ids == NULL) {
		PyThread_release_lock(self->lock);
		PyErr_SetString(PyExc_RuntimeError, "not initialized");
		return NULL;
	}

	get_relative_current_time(self, &now, &sf_now);

	current = to_sonyflake_time(&sf_now);

	if (self->elapsed_time < current) {
		self->elapsed_time = current;
		self->combined_sequence = 0;
	} else if (incr_combined_sequence(self)) {
		self->elapsed_time++;
	}

	PyObject *id = PyLong_FromUnsignedLongLong(compose(self));

	if (!id) {
		PyThread_release_lock(self->lock);
		return NULL;
	}

	PyObject *out = PyList_New(n);

	if (!out) {
		PyThread_release_lock(self->lock);
		Py_DECREF(id);
		return NULL;
	}

	PyList_SetItem(out, 0, id);

	for (Py_ssize_t i = 1; i < n; i++) {
		if (incr_combined_sequence(self)) {
			self->elapsed_time++;
		}

		id = PyLong_FromUnsignedLongLong(compose(self));

		if (!id) {
			PyThread_release_lock(self->lock);
			Py_DECREF(out);
			return NULL;
		}

		PyList_SetItem(out, i, id);
	}

	timespec_get(&sleep_info->now, TIME_UTC);
	from_sonyflake_time(&self->start_time, self->elapsed_time, &sleep_info->future);

	PyThread_release_lock(self->lock);

	return out;
}

static PyObject *sonyflake_repr(PyObject *self) {
	struct sonyflake_state *state = sonyflake_data(self);
	PyObject *repr = atomic_load_explicit(&state->repr, memory_order_acquire);

	if (!repr) {
		PyErr_SetString(PyExc_RuntimeError, "not initialized");
		return NULL;
	}

	Py_INCREF(repr);

	return repr;
}

static PyObject *sonyflake_iternext(PyObject *self) {
	struct sonyflake_state *state = sonyflake_data(self);
	struct sonyflake_next_sleep_info sleep_info;
	PyObject *obj = sonyflake_next(state, &sleep_info);

	if (!obj) {
		return NULL;
	}

	return sonyflake_sleep(obj, &sleep_info);
}

static PyObject *sonyflake_call(PyObject *self, PyObject *args, PyObject *Py_UNUSED(kwargs)) {
	Py_ssize_t n = 0;

	if (!PyArg_ParseTuple(args, "n", &n)) {
		return NULL;
	}

	struct sonyflake_state *state = sonyflake_data(self);
	struct sonyflake_next_sleep_info sleep_info;
	PyObject *obj = sonyflake_next_n(state, n, &sleep_info);

	if (!obj) {
		return NULL;
	}

	return sonyflake_sleep(obj, &sleep_info);
}

static PyObject *sonyflake_raw(PyObject *self, PyObject *arg)
{
	struct sonyflake_state *state = sonyflake_data(self);
	struct sonyflake_next_sleep_info sleep_info;
	PyObject *obj, *duration;
	long n = 0;

	if (arg == NULL || Py_Is(arg, Py_None)) {
		obj = sonyflake_next(state, &sleep_info);
	} else {
		n = PyLong_AsSsize_t(arg);

		if (n == -1 && PyErr_Occurred()) {
			return NULL;
		}

		obj = sonyflake_next_n(state, n, &sleep_info);
	}

	if (!obj) {
		return NULL;
	}

	sub_diff(&sleep_info.future, &sleep_info.now);

	duration = PyFloat_FromDouble(timespec_to_double(&sleep_info.future));

	if (!duration) {
		Py_DECREF(obj);
		return NULL;
	}

	PyObject *result = PyTuple_Pack(2, obj, duration);

	Py_DECREF(obj);
	Py_DECREF(duration);

	return result;
}

PyDoc_STRVAR(sonyflake_doc,
"SonyFlake(*machine_id, start_time=None)\n--\n\n"
"SonyFlake ID generator implementation that combines multiple ID generators into one to improve throughput.\n"
"Upon counter overflow, it switches to the next machine ID and sleeps only when all machine ids are exhausted for time"
"frame of 10ms. This produces always-increasing id sequence.\n"
"\n"
"Important:\n"
"    Implementation uses thread locks and blocking sleeps.\n"
);

static PyMethodDef sonyflake_methods[] = {
	{
		"_raw",
		sonyflake_raw,
		METH_O,
		PyDoc_STR(
			"_raw($self, n, /)\n"
			"--\n\n"
			"Return tuple of id (n=None) or ids (n=int) and time to sleep (in seconds) until next id is available."
		)
	},
	{NULL, NULL, 0, NULL}
};

PyType_Slot sonyflake_type_slots[] = {
	{Py_tp_alloc, PyType_GenericAlloc},
	{Py_tp_dealloc, sonyflake_dealloc},
	{Py_tp_iter, PyObject_SelfIter},
	{Py_tp_iternext, sonyflake_iternext},
	{Py_tp_new, sonyflake_new},
	{Py_tp_init, sonyflake_init},
	{Py_tp_call, sonyflake_call},
	{Py_tp_doc, (void *) sonyflake_doc},
	{Py_tp_repr, sonyflake_repr},
	{Py_tp_methods, sonyflake_methods},
	{0, 0},
};

PyType_Spec sonyflake_type_spec = {
	.name = MODULE_NAME ".SonyFlake",
#ifdef Py_TARGET_ABI3T
	.basicsize = -(int)sizeof(struct sonyflake_state),
#else
	.basicsize = sizeof(struct sonyflake_state),
#endif
	.flags = Py_TPFLAGS_DEFAULT,
	.slots = sonyflake_type_slots,
};
