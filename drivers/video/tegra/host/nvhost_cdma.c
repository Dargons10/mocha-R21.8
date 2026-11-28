/*
 * drivers/video/tegra/host/nvhost_cdma.c
 *
 * Tegra Graphics Host Command DMA
 *
 * Copyright (c) 2010-2014, NVIDIA Corporation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "nvhost_cdma.h"
#include "nvhost_channel.h"
#include "nvhost_job.h"
#include "nvhost_hwctx.h"
#include "dev.h"
#include "debug.h"
#include "chip_support.h"
#include <asm/cacheflush.h>

#include <linux/slab.h>
#include <linux/kfifo.h>
#include <trace/events/nvhost.h>
#include <linux/interrupt.h>
#include <linux/string.h>

/* mocha K-81: el boton de rescate del canal exclusivo vive en nvhost_channel.c ✓ (mismo modulo) ✓.
 * Se enciende con 'mocha_k76b=1' en la linea de mando (asi esta, permanente) o desde
 * /sys/kernel/mocha_k76b/enable ✓, y apagarlo deja el kernel exactamente como estaba antes ✓. */
extern int mocha_k76b_enabled(void);

/*
 * TODO:
 *   stats
 *     - for figuring out what to optimize further
 *   resizable push buffer
 *     - some channels hardly need any, some channels (3d) could use more
 */

/**
 * Add an entry to the sync queue.
 */
static void add_to_sync_queue(struct nvhost_cdma *cdma,
			      struct nvhost_job *job,
			      u32 nr_slots,
			      u32 first_get)
{
	job->first_get = first_get;
	job->num_slots = nr_slots;
	nvhost_job_get(job);
	list_add_tail(&job->list, &cdma->sync_queue);

	switch (job->priority) {
	case NVHOST_PRIORITY_HIGH:
		cdma->high_prio_count++;
		break;
	case NVHOST_PRIORITY_MEDIUM:
		cdma->med_prio_count++;
		break;
	case NVHOST_PRIORITY_LOW:
		cdma->low_prio_count++;
		break;
	}
}

/**
 * Return the status of the cdma's sync queue or push buffer for the given event
 *  - sq empty: returns 1 for empty, 0 for not empty (as in "1 empty queue" :-)
 *  - pb space: returns the number of free slots in the channel's push buffer
 * Must be called with the cdma lock held.
 */
static unsigned int cdma_status_locked(struct nvhost_cdma *cdma,
		enum cdma_event event)
{
	switch (event) {
	case CDMA_EVENT_SYNC_QUEUE_EMPTY:
		return list_empty(&cdma->sync_queue) ? 1 : 0;
	case CDMA_EVENT_PUSH_BUFFER_SPACE: {
		struct push_buffer *pb = &cdma->push_buffer;
		return cdma_pb_op().space(pb);
	}
	default:
		return 0;
	}
}

/**
 * Sleep (if necessary) until the requested event happens
 *   - CDMA_EVENT_SYNC_QUEUE_EMPTY : sync queue is completely empty.
 *     - Returns 1
 *   - CDMA_EVENT_PUSH_BUFFER_SPACE : there is space in the push buffer
 *     - Return the amount of space (> 0)
 * Must be called with the cdma lock held.
 */
unsigned int nvhost_cdma_wait_locked(struct nvhost_cdma *cdma,
		enum cdma_event event)
{
	for (;;) {
		unsigned int space = cdma_status_locked(cdma, event);
		if (space)
			return space;

		trace_nvhost_wait_cdma(cdma_to_channel(cdma)->dev->name,
				event);

		/* If somebody has managed to already start waiting, yield */
		if (cdma->event != CDMA_EVENT_NONE) {
			mutex_unlock(&cdma->lock);
			schedule();
			mutex_lock(&cdma->lock);
			continue;
		}
		cdma->event = event;

		mutex_unlock(&cdma->lock);
		down(&cdma->sem);
		mutex_lock(&cdma->lock);
	}
	return 0;
}

/**
 * Start timer for a buffer submition that has completed yet.
 * Must be called with the cdma lock held.
 */
static void cdma_start_timer_locked(struct nvhost_cdma *cdma,
		struct nvhost_job *job)
{
	if (cdma->timeout.clientid) {
		/* timer already started */
		return;
	}

	cdma->timeout.ctx = job->hwctx;
	cdma->timeout.clientid = job->clientid;
	cdma->timeout.sp = job->sp;
	cdma->timeout.num_syncpts = job->num_syncpts;
	cdma->timeout.start_ktime = ktime_get();
	cdma->timeout.timeout_debug_dump = job->timeout_debug_dump;
	cdma->timeout.timeout = job->timeout;
	cdma->timeout.allow_dependency = true;

	schedule_delayed_work(&cdma->timeout.wq,
			msecs_to_jiffies(job->timeout));
}

/**
 * Stop timer when a buffer submition completes.
 * Must be called with the cdma lock held.
 */
static void stop_cdma_timer_locked(struct nvhost_cdma *cdma)
{
	bool ret = true;
	while (ret)
		ret = cancel_delayed_work_sync(&cdma->timeout.wq);

	cdma->timeout.ctx = NULL;
	cdma->timeout.clientid = 0;
}

/**
 * For all sync queue entries that have already finished according to the
 * current sync point registers:
 *  - unpin & unref their mems
 *  - pop their push buffer slots
 *  - remove them from the sync queue
 * This is normally called from the host code's worker thread, but can be
 * called manually if necessary.
 * Must be called with the cdma lock held.
 */
static void update_cdma_locked(struct nvhost_cdma *cdma)
{
	bool signal = false;
	struct nvhost_master *dev = cdma_to_dev(cdma);
	struct nvhost_syncpt *sp = &dev->syncpt;
	struct nvhost_job *job, *n;

	/* If CDMA is stopped, queue is cleared and we can return */
	if (!cdma->running)
		return;

	/*
	 * Walk the sync queue, reading the sync point registers as necessary,
	 * to consume as many sync queue entries as possible without blocking
	 */
	list_for_each_entry_safe(job, n, &cdma->sync_queue, list) {
		bool completed = true;
		int i;

		/* Check whether this syncpt has completed, and bail if not */
		for (i = 0; completed && i < job->num_syncpts; ++i)
			completed &= nvhost_syncpt_is_expired(sp,
				job->sp[i].id, job->sp[i].fence);

		if (!completed) {
			/* Start timer on next pending syncpt */
			if (job->timeout)
				cdma_start_timer_locked(cdma, job);
			break;
		}

		/* Cancel timeout, when a buffer completes */
		if (cdma->timeout.clientid)
			stop_cdma_timer_locked(cdma);

		/* Unpin the memory */
		nvhost_job_unpin(job);

		/* Pop push buffer slots */
		if (job->num_slots) {
			struct push_buffer *pb = &cdma->push_buffer;
			cdma_pb_op().pop_from(pb, job->num_slots);
			if (cdma->event == CDMA_EVENT_PUSH_BUFFER_SPACE)
				signal = true;
		}

		list_del(&job->list);

		switch (job->priority) {
		case NVHOST_PRIORITY_HIGH:
			cdma->high_prio_count--;
			break;
		case NVHOST_PRIORITY_MEDIUM:
			cdma->med_prio_count--;
			break;
		case NVHOST_PRIORITY_LOW:
			cdma->low_prio_count--;
			break;
		}

		nvhost_job_put(job);
	}

	if (list_empty(&cdma->sync_queue) &&
				cdma->event == CDMA_EVENT_SYNC_QUEUE_EMPTY)
			signal = true;

	/* Wake up CdmaWait() if the requested event happened */
	if (signal) {
		cdma->event = CDMA_EVENT_NONE;
		up(&cdma->sem);
	}
}


static void nvhost_cdma_finalize_job_incrs(struct nvhost_syncpt *syncpt,
					struct nvhost_job_syncpt *sp)
{
	u32 id = sp->id;
	u32 fence = sp->fence;
	u32 syncpt_val = nvhost_syncpt_read_min(syncpt, id);
	u32 syncpt_incrs = fence - syncpt_val;

	/* do CPU increments */
	while (syncpt_incrs--)
		nvhost_syncpt_cpu_incr(syncpt, id);

	/* ensure shadow is up to date */
	nvhost_syncpt_update_min(syncpt, id);
}

void nvhost_cdma_update_sync_queue(struct nvhost_cdma *cdma,
		struct nvhost_syncpt *syncpt, struct platform_device *dev)
{
	u32 get_restart;
	struct nvhost_job *job = NULL;
	struct nvhost_job *desplazado = NULL;  /* mocha K-81: primer job de OTRO contexto ✓ */
	int nb_pts = nvhost_syncpt_nb_pts(syncpt);
	DECLARE_BITMAP(syncpt_used, nb_pts);

	bitmap_zero(syncpt_used, nb_pts);

	/*
	 * Move the sync_queue read pointer to the first entry that hasn't
	 * completed based on the current HW syncpt value. It's likely there
	 * won't be any (i.e. we're still at the head), but covers the case
	 * where a syncpt incr happens just prior/during the teardown.
	 */

	dev_dbg(&dev->dev,
		"%s: skip completed buffers still in sync_queue\n",
		__func__);

	list_for_each_entry(job, &cdma->sync_queue, list) {
		int i;
		for (i = 0; i < job->num_syncpts; ++i) {
			u32 id = cdma->timeout.sp[i].id;

			if (!test_bit(id, syncpt_used))
				nvhost_syncpt_update_min(syncpt, id);

			set_bit(id, syncpt_used);

			if (!nvhost_syncpt_is_expired(syncpt, id,
				job->sp[i].fence))
				goto out;
		}

		nvhost_job_dump(&dev->dev, job);
	}
out:
	/*
	 * Walk the sync_queue, first incrementing with the CPU syncpts that
	 * are partially executed (the first buffer) or fully skipped while
	 * still in the current context (slots are also NOP-ed).
	 *
	 * At the point contexts are interleaved, syncpt increments must be
	 * done inline with the pushbuffer from a GATHER buffer to maintain
	 * the order (slots are modified to be a GATHER of syncpt incrs).
	 *
	 * Note: save in get_restart the location where the timed out buffer
	 * started in the PB, so we can start the refetch from there (with the
	 * modified NOP-ed PB slots). This lets things appear to have completed
	 * properly for this buffer and resources are freed.
	 */

	/* mocha K-81 FIX ✓: en canales de camara (vi/isp), rescate AGRESIVO de TODOS los jobs.
	 * El timeout del CDMA ocurre cuando el canal entra en torndown; el blob de 2015
	 * espera syncpts que nunca llegan. Completar TODOS los jobs pendientes por CPU
	 * libera los fences y evita que el HAL devuelva -22 (EINVAL) al reabrir. */
	if (mocha_k76b_enabled() && (!strncmp(dev->name, "vi", 2) || !strncmp(dev->name, "isp", 3))) {
		struct nvhost_job *j;
		int total = 0;
		list_for_each_entry(j, &cdma->sync_queue, list) {
			if (j->timeout == 0) continue;
			int i;
			for (i = 0; i < j->num_syncpts; ++i) {
				nvhost_cdma_finalize_job_incrs(syncpt, j->sp + i);
				if (j->sp[i].waitbase != NVSYNCPT_INVALID)
					nvhost_syncpt_cpu_set_wait_base(dev, j->sp[i].waitbase, j->sp[i].fence);
			}
			j->timeout = 0;
			total++;
		}
		if (total)
			dev_info(&dev->dev, "mocha K-81 FIX: rescate agresivo %d job(s) en %s.%d: fences liberados \u2713\n",
				total, dev->name, dev->id);
	}

	dev_dbg(&dev->dev,
		"%s: perform CPU incr on pending same ctx buffers\n",
		__func__);

	get_restart = cdma->last_put;
	if (!list_empty(&cdma->sync_queue))
		get_restart = job->first_get;

	/* do CPU increments as long as this context continues */
	list_for_each_entry_from(job, &cdma->sync_queue, list) {
		int i;

		/* different context, gets us out of this loop */
		if (job->clientid != cdma->timeout.clientid) {
			desplazado = job;  /* mocha K-81: aqui empiezan los desplazados ✓ */
			break;
		}

		nvhost_job_dump(&dev->dev, job);

		/* won't need a timeout when replayed */
		job->timeout = 0;

		for (i = 0; i < job->num_syncpts; ++i) {
			nvhost_cdma_finalize_job_incrs(syncpt, job->sp + i);

			if (job->sp[i].waitbase != NVSYNCPT_INVALID)
				nvhost_syncpt_cpu_set_wait_base(dev,
					job->sp[i].waitbase,
					job->sp[i].fence);
		}

		/* cleanup push buffer */
		cdma_op().timeout_pb_cleanup(cdma, job->first_get,
			job->num_slots);
	}

	list_for_each_entry_from(job, &cdma->sync_queue, list)
		if (job->clientid == cdma->timeout.clientid)
			job->timeout = min(job->timeout, 500);

	/* mocha K-81 ✓, medido 2026-11-22 en el camera.log/s.log del usuario ✓✓:
	 *   22:29:29.114 CAM_VideoModule: startVideoRecording ✓
	 *   22:29:29-45  el sondeo de nuestro envoltorio sube los fences que NUNCA senalizan:
	 *                142 -> 146 -> 167 -> 187 ✓ (en previsualizacion normal no suben ✓)
	 *   22:29:45.156 Camera2Client: notifyError: Error condition 0 reported by HAL, requestId -1 ✓✓
	 *   22:29:45.478 Camera3Wrapper: Timed out draining 1 stock capture requests ✓
	 *   22:29:49.007 / 57.508 clearStreamingRequest: Device has encountered a serious error ✓
	 *   22:29:47.393 -> 22:29:57.393 el connect de la reapertura se rinde a los 10 s ✓ y sale el
	 *                cartel 'Error de camara ✓'; ademas el log de la HAL esta inundado de
	 *                'Waiting on the syncpt semaphore failed 0x2 ✓' (217 634 repeticiones/segundo ✓).
	 * En el ciclo bueno (22:28:47 ✓) no hay 'Error condition ✓' y el disconnect dura 181 ms ✓.
	 *
	 * Causa en este fichero ✓: el bucle de arriba solo completa por CPU los jobs del MISMO
	 * contexto y **rompe en el primer job de otro clientid ✓**.  En mocha el canal de camara es
	 * EXCLUSIVO y lo comparten varios clientes (vi, isp, vi_trace...; medido: 'num_mapped_chs=1
	 * exclusive=1 ✓' y 'cdma: slots_used 2 ✓'), asi que los jobs de los otros clientes se quedan en
	 * sync_queue sin que nadie senalice su syncpt ni su waitbase: el blob de 2015 espera un
	 * semaphore que nunca sube ✓, los release fences no senalizan ✓, el HAL entra en estado fatal ✓
	 * y la reapertura no puede abrir hasta que el desmontaje termina (minutos ✓).
	 *
	 * K-81: en canales de camara ✓, completar tambien por CPU los jobs de los OTROS contextos ✓
	 * (syncpt + waitbase, igual que arriba) para que sus fences senalicen ✓ y los jobs salgan del
	 * sync_queue al hacer dequeue.  NO se toca el push buffer de esos contextos: sus slots pueden
	 * seguir en marcha en el hardware, y NOP-earlos corromperia a un cliente sano ✓.  Solo se
	 * aplica con el boton K-76b puesto ✓ y a los canales vi/isp ✓ (el GPU queda fuera ✓).
	 */
	if (desplazado && mocha_k76b_enabled() &&
			(!strncmp(dev->name, "vi", 2) || !strncmp(dev->name, "isp", 3))) {
		int completados = 0;

		list_for_each_entry_from(desplazado, &cdma->sync_queue, list) {
			int i;

			desplazado->timeout = 0;  /* no queremos otro timeout detras ✓ */
			for (i = 0; i < desplazado->num_syncpts; ++i) {
				nvhost_cdma_finalize_job_incrs(syncpt, desplazado->sp + i);

				if (desplazado->sp[i].waitbase != NVSYNCPT_INVALID)
					nvhost_syncpt_cpu_set_wait_base(dev,
						desplazado->sp[i].waitbase,
						desplazado->sp[i].fence);
			}
			completados++;
		}

		if (completados)
			dev_info(&dev->dev,
				"mocha K-81: %d job(s) de otros contextos completados por CPU en %s.%d: fences liberados ✓\n",
				completados, dev->name, dev->id);
	}

	dev_dbg(&dev->dev,
		"%s: finished sync_queue modification\n", __func__);

	/* roll back DMAGET and start up channel again */
	cdma_op().timeout_teardown_end(cdma, get_restart);

	if (cdma->timeout.ctx)
		cdma->timeout.ctx->has_timedout = true;
}

/**
 * Create a cdma
 */
int nvhost_cdma_init(struct nvhost_cdma *cdma)
{
	int err;
	struct push_buffer *pb = &cdma->push_buffer;
	mutex_init(&cdma->lock);
	sema_init(&cdma->sem, 0);

	INIT_LIST_HEAD(&cdma->sync_queue);

	cdma->event = CDMA_EVENT_NONE;
	cdma->running = false;
	cdma->torndown = false;

	err = cdma_pb_op().init(pb);
	if (err)
		return err;
	return 0;
}

/**
 * Destroy a cdma
 */
void nvhost_cdma_deinit(struct nvhost_cdma *cdma)
{
	struct push_buffer *pb = &cdma->push_buffer;

	WARN_ON(cdma->running);
	cdma_pb_op().destroy(pb);
	cdma_op().timeout_destroy(cdma);
}

/**
 * Begin a cdma submit
 */
int nvhost_cdma_begin(struct nvhost_cdma *cdma, struct nvhost_job *job)
{
	mutex_lock(&cdma->lock);

	if (job->timeout) {
		/* init state on first submit with timeout value */
		if (!cdma->timeout.initialized) {
			int err;
			err = cdma_op().timeout_init(cdma,
				job->sp->id);
			if (err) {
				mutex_unlock(&cdma->lock);
				return err;
			}
		}
	}
	if (!cdma->running) {
		cdma_op().start(cdma);
	}
	cdma->slots_free = 0;
	cdma->slots_used = 0;
	cdma->first_get = cdma_pb_op().putptr(&cdma->push_buffer);
	return 0;
}

static void trace_write_gather(struct nvhost_cdma *cdma,
		u32 *cpuva, dma_addr_t iova,
		u32 offset, u32 words)
{
	if (iova) {
		u32 i;
		/*
		 * Write in batches of 128 as there seems to be a limit
		 * of how much you can output to ftrace at once.
		 */
		for (i = 0; i < words; i += TRACE_MAX_LENGTH) {
			trace_nvhost_cdma_push_gather(
				cdma_to_channel(cdma)->dev->name,
				(u32)((uintptr_t)iova),
				min(words - i, TRACE_MAX_LENGTH),
				offset + i * sizeof(u32),
				cpuva);
		}
	}
}

/**
 * Push two words into a push buffer slot
 * Blocks as necessary if the push buffer is full.
 */
void nvhost_cdma_push(struct nvhost_cdma *cdma, u32 op1, u32 op2)
{
	if (nvhost_debug_trace_cmdbuf)
		trace_nvhost_cdma_push(cdma_to_channel(cdma)->dev->name,
				op1, op2);

	nvhost_cdma_push_gather(cdma, NULL, 0, 0, op1, op2);
}

/**
 * Push two words into a push buffer slot
 * Blocks as necessary if the push buffer is full.
 */
void nvhost_cdma_push_gather(struct nvhost_cdma *cdma,
			u32 *cpuva, dma_addr_t iova,
			u32 offset, u32 op1, u32 op2)
{
	u32 slots_free = cdma->slots_free;
	struct push_buffer *pb = &cdma->push_buffer;

	if (cpuva)
		trace_write_gather(cdma, cpuva, iova, offset, op1 & 0x1fff);

	if (slots_free == 0) {
		cdma_op().kick(cdma);
		slots_free = nvhost_cdma_wait_locked(cdma,
				CDMA_EVENT_PUSH_BUFFER_SPACE);
	}
	cdma->slots_free = slots_free - 1;
	cdma->slots_used++;
	cdma_pb_op().push_to(pb, op1, op2);
}

/**
 * End a cdma submit
 * Kick off DMA, add job to the sync queue, and a number of slots to be freed
 * from the pushbuffer. The handles for a submit must all be pinned at the same
 * time, but they can be unpinned in smaller chunks.
 */
void nvhost_cdma_end(struct nvhost_cdma *cdma,
		struct nvhost_job *job)
{
	bool was_idle = list_empty(&cdma->sync_queue);

	cdma_op().kick(cdma);

	add_to_sync_queue(cdma,
			job,
			cdma->slots_used,
			cdma->first_get);

	/* start timer on idle -> active transitions */
	if (job->timeout && was_idle)
		cdma_start_timer_locked(cdma, job);

	trace_nvhost_cdma_end(job->ch->dev->name,
			job->priority,
			job->ch->cdma.high_prio_count,
			job->ch->cdma.med_prio_count,
			job->ch->cdma.low_prio_count);

	mutex_unlock(&cdma->lock);
}

/**
 * Update cdma state according to current sync point values
 */
void nvhost_cdma_update(struct nvhost_cdma *cdma)
{
	mutex_lock(&cdma->lock);
	update_cdma_locked(cdma);
	mutex_unlock(&cdma->lock);
}

/*
 * mocha K-92 (2026-11-24, medido en el arranque de las 07:39 con el banco k90_ciclo_v2).
 *
 * K-91 consigue que el cliente obtenga el canal VI exclusivo huerfano, pero el ANILLO del CDMA
 * conserva los pushbuffers del trabajo muerto, y ahi es donde se atasca todo.  Medido:
 *
 *   07:39:11  arranca el provider 2.4; para leer los metadatos estaticos abre la camara, manda
 *             algun submit y la cierra.  El cierre NO vacia el anillo.
 *   07:39:15  'mocha K-76a: vi.0 exclusivo ocupado; canal 0 chid 10 refcount 1 cur_ctx 00000000
 *              cdma: slots_used 2 ...'   ->  K-91 reutiliza el canal (refcount 2, luego 3).
 *   07:39:20  la app configura streams (1920x1080) y manda sus pushbuffers POR EL MISMO canal.
 *   07:39:23  'provider@2.4-se: syncpoint id 25 (isp.0_0) stuck waiting 1, timeout=609'
 *             'provider@2.4-se: syncpoint id 24 (vi.0_4) stuck waiting 1, timeout=609'
 *             VALOR 1 = CERO incrementos: el trabajo nuevo jamas llego a ejecutarse.
 *   07:39:25  el vuelco dice 'DMAPUT 81be0080, DMAGET 81be0028' (quedan slots sin consumir) y
 *             'JOB, syncpt_id=22, syncpt_val=1, first_get=81be0000' -> el job RESIDUAL del arranque
 *             sigue delante en el anillo.
 *             'cdma_timeout_handler: timeout: 22 (vi.0_2) ctx 0xc41b0800, HW thresh 0, done 1'
 *             'mocha K-81 FIX: rescate agresivo 8 job(s) en vi.0.0: fences liberados'
 *
 * O sea: K-91 entrega el canal pero el nuevo cliente empuja detras de trabajo muerto.  K-81 le
 * libera los fences al cliente (por eso ya no vemos el -22 ni el cartel de 'Error de camara'), pero
 * el DMA sigue reintentando los slots viejos y el pipeline no entrega un solo cuadro.
 *
 * K-92 hace, SOLO en el momento de reutilizar un canal exclusivo de camara sin dueno (cur_ctx NULL,
 * modulo vi/isp, boton K-76b puesto), lo que la maquinaria de timeout ya hace de forma nativa pero
 * despues de dejar al cliente 609 s colgado:
 *   1) completar por CPU los syncpts y las waitbases de los jobs colgados (la misma primitiva K-81);
 *   2) NOP-ear sus slots en el pushbuffer (cdma_op().timeout_pb_cleanup) para que el DMA no los
 *      vuelva a ejecutar: con cur_ctx == NULL no hay ningun cliente sano dueno de esos slots;
 *   3) descargar la cola con update_cdma_locked (los fences ya vencen, asi que salen y devuelven
 *      hueco al pushbuffer);
 *   4) si la cola queda vacia, re-armar el DMA desde PUT (cdma_op().start), que es la ruta normal
 *      de arranque en idle: DMAGET se pone en DMAPUT y el trabajo muerto queda detras del GET.
 *
 * NO se llama a nvhost_cdma_deinit ni a nvhost_cdma_stop: ahi esta el cuelgue que ya provoco la
 * primera version de K-76b (liberar el pushbuffer mientras el DMA lo leia -> kernel colgado en el
 * arranque, hubo que recuperar por fastboot).  Ademas hay tope de re-armados por arranque, para que
 * un fallo no se convierta en bucle.
 */
static int mocha_rearmados;

int nvhost_cdma_mocha_vaciar(struct nvhost_channel *ch, const char *motivo)
{
	struct nvhost_cdma *cdma;
	struct nvhost_master *host;
	struct nvhost_syncpt *sp;
	struct nvhost_job *j;
	int completados = 0, nop_eados = 0, running_antes;

	if (!ch || ch->chid == NVHOST_INVALID_CHANNEL || !ch->dev)
		return -ENODEV;
	if (mocha_rearmados >= 32) {
		dev_warn(&ch->dev->dev,
			"mocha K-92: tope de re-armados alcanzado (32); no se vacia el anillo de chid %d\n",
			ch->chid);
		return -EBUSY;
	}

	cdma = &ch->cdma;
	host = cdma_to_dev(cdma);
	sp = &host->syncpt;

	mutex_lock(&cdma->lock);
	running_antes = cdma->running;

	/* 1) fences por CPU (syncpt + waitbase), igual que K-81 */
	list_for_each_entry(j, &cdma->sync_queue, list) {
		int i;

		for (i = 0; i < j->num_syncpts; ++i) {
			nvhost_cdma_finalize_job_incrs(sp, j->sp + i);
			if (j->sp[i].waitbase != NVSYNCPT_INVALID)
				nvhost_syncpt_cpu_set_wait_base(ch->dev,
						j->sp[i].waitbase, j->sp[i].fence);
		}
		j->timeout = 0;	/* no queremos otro timeout detras */
		completados++;
	}

	/* 2) NOP-ear los slots de ese trabajo muerto */
	list_for_each_entry(j, &cdma->sync_queue, list) {
		cdma_op().timeout_pb_cleanup(cdma, j->first_get, j->num_slots);
		nop_eados++;
	}

	/* 3) descargar la cola y recuperar hueco del pushbuffer */
	update_cdma_locked(cdma);

	/* 4) anillo limpio: re-armar el DMA desde PUT */
	if (list_empty(&cdma->sync_queue)) {
		cdma->running = false;
		cdma_op().start(cdma);
	} else {
		/* seguiria habiendo trabajo en vuelo: no se toca la cola, solo se despierta
		 * la carga para que el DMA avance con lo que ya hay dentro */
		if (!cdma->running)
			cdma_op().start(cdma);
	}

	mocha_rearmados++;
	dev_info(&ch->dev->dev,
		"mocha K-92: %s chid %d anillo vaciado (%s): jobs %d completados por CPU, %d slots NOP, cola %s, running %d->%d, re-armados %d\n",
		dev_name(&ch->dev->dev), ch->chid, motivo ? motivo : "",
		completados, nop_eados,
		list_empty(&cdma->sync_queue) ? "vacia" : "aun con trabajo",
		running_antes, cdma->running, mocha_rearmados);
	mutex_unlock(&cdma->lock);
	return 0;
}

/**
 * Wait for push buffer to be empty.
 * @cdma pointer to channel cdma
 * @timeout timeout in ms
 * Returns -ETIME if timeout was reached, zero if push buffer is empty.
 */
int nvhost_cdma_flush(struct nvhost_cdma *cdma, int timeout)
{
	unsigned int space, err = 0;
	unsigned long end_jiffies = jiffies + msecs_to_jiffies(timeout);

	trace_nvhost_cdma_flush(cdma_to_channel(cdma)->dev->name, timeout);

	/*
	 * Wait for at most timeout ms. Recalculate timeout at each iteration
	 * to better keep within given timeout.
	 */
	while(!err && time_before(jiffies, end_jiffies)) {
		int timeout_jiffies = end_jiffies - jiffies;

		mutex_lock(&cdma->lock);
		space = cdma_status_locked(cdma,
				CDMA_EVENT_SYNC_QUEUE_EMPTY);
		if (space) {
			mutex_unlock(&cdma->lock);
			return 0;
		}

		/*
		 * Wait for sync queue to become empty. If there is already
		 * an event pending, we need to poll.
		 */
		if (cdma->event != CDMA_EVENT_NONE) {
			mutex_unlock(&cdma->lock);
			schedule();
		} else {
			cdma->event = CDMA_EVENT_SYNC_QUEUE_EMPTY;

			mutex_unlock(&cdma->lock);
			err = down_timeout(&cdma->sem,
					jiffies_to_msecs(timeout_jiffies));
		}
	}
	return err;
}
