/*
* Copyright (c) Dish Technologies
* All Rights Reserved
* Confidential Property of Dish Technologies
*
* THE MATERIAL CONTAINED HEREIN MAY ONLY BE USED SUBJECT TO AN EXECUTED
* AGREEMENT BETWEEN THE USER AND DISH TECHNOLOGIES
* DISCLOSURE OF THIS MATERIAL IS STRICTLY PROHIBITED EXCEPT SUBJECT TO
* THE TERMS OF SUCH AN AGREEMENT.
*/
/**
* \file   error_detection.c
* \author Rakesh Ramesh
* \date   01-12-2026
*
* \brief  player health error detection
*/
#include <pthread.h>

#include "player_health.h"
#ifdef RTR_SUPPORT
#include "rtr_alerts.h"
#include "esosal_realtime_tracker.h"
#endif /* RTR_SUPPORT */

#define MAX_WORKLOADS                                 (36)
#define MAX_WORKFORCE_THREADS                         (4)      /* At anytime only 4 decoders are active */
#define ERROR_DETECTION_INTERVAL_SEC                  (1)      /* The error detection runs on polling mechanism once every specified seconds*/
#define WORKLOAD_WAIT_TIMEOUT_SEC                     (5)      /* If there is no workload for the threads the wait timesout at 5s.
                                                                  This is done to prevent a hang. The wait starts again post the timeout. */

typedef struct
{
   pthread_mutex_t            workload_mutex;            /* Synchronize workload queue access. */
   pthread_cond_t             new_work_added;            /* Signals any worker threads that are waiting for work. */
   size_t                     num_workloads;             /* Number of workloads queued right now. */
   size_t                     pop_index;                 /* Pop the next workload from this index. */
   size_t                     push_index;                /* Push a new workload to this index. */
   ERROR_DETECTION_WORKLOAD   workloads[MAX_WORKLOADS];  /* Fixed size, circular workload queue. */
} WORKFORCE_X;

static WORKFORCE_X gx_workforce =
{
   .workload_mutex   = PTHREAD_MUTEX_INITIALIZER,
   .new_work_added   = PTHREAD_COND_INITIALIZER
};

static void error_detection_handle_wait_expired(HAL_PLAY_OUTPUT output);

/**
 *  \brief Obtains the next availiable workload.
 *
 *  \param px_workload Points to the workload to populate.
 *
 *  \return PLAYER_HEALTH_ERROR_E
 *
 *  \author Kyle Kibiloski
 *
 *  \details If no workloads are availiable, the thread will wait.
 */
static PLAYER_HEALTH_ERROR_E error_detection_get_workload(ERROR_DETECTION_WORKLOAD *px_workload)
{
   PLAYER_HEALTH_ERROR_E e_ret_val = ePLAYER_HEALTH_FAILURE;
   struct timespec timeout;
   int i_ret;

   if (NULL == px_workload)
   {
      LOG_ERROR("%s(): Invalid argument passed", __func__);
   }
   else
   {
      if (0 == pthread_mutex_lock(&gx_workforce.workload_mutex))
      {
         while (0 == gx_workforce.num_workloads)
         {
            clock_gettime(CLOCK_REALTIME, &timeout);
            timeout.tv_sec += WORKLOAD_WAIT_TIMEOUT_SEC;
            i_ret = pthread_cond_timedwait(&gx_workforce.new_work_added, &gx_workforce.workload_mutex, &timeout);

            if (ETIMEDOUT == i_ret)
            {
               LOG_1("%s(): Timeout waiting for workload", __func__);
            }
            else if (0 != i_ret)
            {
               LOG_ERROR("%s(): pthread_cond_timedwait error: %d", __func__, i_ret);
            }
         }
         /* Pop the next workload from the queue. */
         *px_workload = gx_workforce.workloads[gx_workforce.pop_index];
         /* This is a circular queue, so the index will wrap to the start if it reaches MAX_WORKLOADS */
         gx_workforce.pop_index = (gx_workforce.pop_index + 1) % MAX_WORKLOADS;
         gx_workforce.num_workloads--;
         e_ret_val = ePLAYER_HEALTH_SUCCESS;

         pthread_mutex_unlock(&gx_workforce.workload_mutex);
      }
      else
      {
         LOG_ERROR("%s(): Unrecoverable mutex error occured!", __func__);
      }
   }
   return e_ret_val;
}

/**
 *  \brief Checks if the workload indicates a black screen condition by examining
 *  whether the decoder has started, if it's muted, or if the presentation
 *  timestamp is zero.
 *
 *  \param px_workload  Pointer to workload structure containing decoder status information
 *
 *  \return PLAYER_HEALTH_ERROR_E - ePLAYER_HEALTH_SUCCESS if black screen detected,
 *                                  ePLAYER_HEALTH_FAILURE otherwise
 *
 *  \author Rakesh Ramesh
 */
static PLAYER_HEALTH_ERROR_E error_detection_black_screen(const ERROR_DETECTION_WORKLOAD *px_workload)
{
   PLAYER_HEALTH_ERROR_E e_ret_val = ePLAYER_HEALTH_FAILURE;

   if (NULL == px_workload)
   {
      LOG_ERROR("%s(): Invalid argument", __func__);
   }
   else
   {
      if ((false == px_workload->started) ||
          (true  == px_workload->muted) ||
          (0x00  == px_workload->pts))
      {
         LOG_0("%s(): Blackscreen detected for decoder %d", __func__, px_workload->output);
        #ifdef RTR_SUPPORT
         RTR_ALERT(true, RTR_MODULE_ID_PLAYER_HEALTH, RTR_ALERT_ID_PLAYER_HEALTH_BLACK_SCREEN, "");
        #endif /* RTR_SUPPORT */
         e_ret_val = ePLAYER_HEALTH_SUCCESS;
      }
   }
   return e_ret_val;
}

/**
 *  \brief Checks if the presentation timestamp has remained unchanged since the
 *  previous check, indicating a frozen frame. Maintains the previous PTS
 *  value for comparison across invocations.
 *
 *  \param px_workload  Pointer to workload structure containing decoder status information
 *
 *  \return PLAYER_HEALTH_ERROR_E - ePLAYER_HEALTH_SUCCESS if frame freeze detected,
 *                                  ePLAYER_HEALTH_FAILURE otherwise
 *
 *  \author Rakesh Ramesh
 */
static PLAYER_HEALTH_ERROR_E error_detection_frame_freeze(const ERROR_DETECTION_WORKLOAD *px_workload)
{
   PLAYER_HEALTH_ERROR_E e_ret_val = ePLAYER_HEALTH_FAILURE;
   static int prev_pts[HAL_PLAY_OUTPUT_MAX] = {0};
   static pthread_mutex_t prev_pts_mutex = PTHREAD_MUTEX_INITIALIZER;

   if (NULL == px_workload)
   {
      LOG_ERROR("%s(): Invalid arguments", __func__);
   }
   else
   {
      if (0 == pthread_mutex_lock(&prev_pts_mutex))
      {
         if (prev_pts[px_workload->output] == px_workload->pts)
         {
            LOG_0("%s(): Frame freeze detected for decoder %d", __func__, px_workload->output);
           #ifdef RTR_SUPPORT
            RTR_ALERT(true, RTR_MODULE_ID_PLAYER_HEALTH, RTR_ALERT_ID_PLAYER_HEALTH_FRAME_FREEZE, "");
           #endif /* RTR_SUPPORT */
            e_ret_val = ePLAYER_HEALTH_SUCCESS;
         }
         else
         {
            prev_pts[px_workload->output] = px_workload->pts;
         }
         pthread_mutex_unlock(&prev_pts_mutex);
      }
      else
      {
         LOG_ERROR("%s(): Unrecoverable mutex error occured!", __func__);
      }
   }
   return e_ret_val;
}

/**
 *  \brief Processes a workload by performing black screen and frame freeze detection.
 *  If either condition is detected, sends a message to QoS for
 *  reporting the error condition.
 *
 *  \param px_workload  Pointer to workload structure containing decoder status information
 *
 *  \return void
 *
 *  \author Rakesh Ramesh
 */
static void error_detection_handle_workload(const ERROR_DETECTION_WORKLOAD *px_workload)
{
   PLAYER_HEALTH_ERROR_E e_ret_val = ePLAYER_HEALTH_FAILURE;

   if (NULL == px_workload)
   {
      LOG_ERROR("%s(): Invalid arguments", __func__);
   }
   else
   {
      e_ret_val = error_detection_black_screen(px_workload);
      if (ePLAYER_HEALTH_FAILURE == e_ret_val)
      {
         e_ret_val = error_detection_frame_freeze(px_workload);
         if (ePLAYER_HEALTH_SUCCESS == e_ret_val)
         {
            /* TODO: Send msg to QoS */
         }
      }
      else
      {
         /* TODO: Send msg to QoS */
      }
   }

   return;
}

/**
 *  \brief Worker thread task.
 *
 *  \param p_arg  Not used
 *
 *  \return void* - Not used
 *
 *  \author Kyle Kibiloski
 */
static void* error_detection_worker_thread(void *p_arg)
{
   ERROR_DETECTION_WORKLOAD x_workload;
   PLAYER_HEALTH_ERROR_E e_ret_val = ePLAYER_HEALTH_FAILURE;

   while (true)
   {
      memset(&x_workload, 0, sizeof(x_workload));
      /* Will wait until there is a new workload. */
      e_ret_val = error_detection_get_workload(&x_workload);
      if (ePLAYER_HEALTH_SUCCESS == e_ret_val)
      {
         error_detection_handle_workload(&x_workload);
      }
      else
      {
         LOG_ERROR("%s(): Failed to get workload", __func__);
      }
   }

   return NULL;
}

/**
 *  \brief Creates the inital worker threads for the threadpool.
 *
 *  \param None
 *
 *  \return void
 *
 *  \author Kyle Kibiloski
 */
static void error_detection_setup_workforce_threadpool(void)
{
   unsigned int   i;
   pthread_t      tid;

   for (i = 0; i < MAX_WORKFORCE_THREADS; i++)
   {
      if (0 == pthread_create(&tid, NULL, error_detection_worker_thread, NULL))
      {
         pthread_detach(tid);
      }
      else
      {
         LOG_ERROR("%s(): Failed to create all worker threads!", __func__);
         break;
      }
   }

   LOG_0("%s(): Created (%u of %u) worker threads.", __func__, i, MAX_WORKFORCE_THREADS);
}

/**
 *  \brief This is a failsafe to ensure the threadpool has been
 *         setup at least once.
 *
 *  \param None
 *
 *  \return void
 *
 *  \author Kyle Kibiloski
 */
static void error_detection_ensure_workforce_setup(void)
{
   static pthread_once_t setup = PTHREAD_ONCE_INIT;

   pthread_once(&setup, error_detection_setup_workforce_threadpool);
}

/**
 *  \brief Adds the given workload to the queue that will be processed by the workforce.
 *
 *  \param workload Points to the workload to queue.
 *
 *  \return void
 *
 *  \author Kyle Kibiloski
 */
static PLAYER_HEALTH_ERROR_E error_detection_add_new_workload(const ERROR_DETECTION_WORKLOAD *px_workload)
{
   PLAYER_HEALTH_ERROR_E e_ret_val = ePLAYER_HEALTH_FAILURE;

   error_detection_ensure_workforce_setup();

   if (0 == pthread_mutex_lock(&gx_workforce.workload_mutex))
   {
      if (gx_workforce.num_workloads < MAX_WORKLOADS)
      {
         /* Push the new workload onto the queue. */
         gx_workforce.workloads[gx_workforce.push_index].output  = px_workload->output;
         gx_workforce.workloads[gx_workforce.push_index].muted   = px_workload->muted;
         gx_workforce.workloads[gx_workforce.push_index].started = px_workload->started;
         gx_workforce.workloads[gx_workforce.push_index].pts     = px_workload->pts;
         /* This is a circular queue, so the index will wrap to the start if it reaches MAX_WORKLOADS */
         gx_workforce.push_index = (gx_workforce.push_index + 1) % MAX_WORKLOADS;
         gx_workforce.num_workloads++;
         pthread_cond_signal(&gx_workforce.new_work_added);
         e_ret_val = ePLAYER_HEALTH_SUCCESS;
      }
      else
      {
         LOG_ERROR("%s(): Workload queue is full! Dropped callback!", __func__);
      }

      pthread_mutex_unlock(&gx_workforce.workload_mutex);
   }
   else
   {
      LOG_ERROR("%s(): Unrecoverable mutex error occured!", __func__);
   }

   return e_ret_val;
}

/**
 *  \brief Monitors active decoders and adds workload for error detection.
 *
 *  \param None
 *
 *  \return PLAYER_HEALTH_ERROR_E - ePLAYER_HEALTH_SUCCESS if decoder monitor was success,
 *                                  ePLAYER_HEALTH_FAILURE otherwise
 *
 *  \author Rakesh Ramesh
 */
static PLAYER_HEALTH_ERROR_E error_detection_decoder_monitor(void)
{
   HAL_VIDEO_DECODER_COMPLETE_STATUS  x_decoder_complete_status;
   PLAYER_HEALTH_ERROR_E e_ret_val = ePLAYER_HEALTH_FAILURE;
   int i = 0;
   HAL_PLAY_OUTPUT output[MAX_NUMBER_OF_DECODERS] = {
                                                        HAL_PLAY_OUTPUT_0,
                                                        HAL_PLAY_OUTPUT_1,
                                                        HAL_PLAY_MULTIVIEW_0,
                                                        HAL_PLAY_MULTIVIEW_1,
                                                        HAL_PLAY_MULTIVIEW_2,
                                                        HAL_PLAY_MULTIVIEW_3
                                                     };

   for (i = 0; i < MAX_NUMBER_OF_DECODERS; i++)
   {
      if (false == state_get_monitoring_for_decoder(output[i]))
      {
         x_decoder_complete_status.x_decoder_status[i].output = HAL_PLAY_OUTPUT_MAX;
      }
      else
      {
         if (true == state_get_wait_for_decoder(output[i]))
         {
            LOG_0("%s(): wait enabled for decoder %d", __func__, output[i]);
            x_decoder_complete_status.x_decoder_status[i].output = HAL_PLAY_OUTPUT_MAX;
            if (true == state_get_wait_expired_for_decoder(output[i]))
            {
               LOG_ERROR("%s(): wait expired for decoder %d", __func__, output[i]);
               error_detection_handle_wait_expired(output[i]);
            }
         }
         else
         {
            x_decoder_complete_status.x_decoder_status[i].output = output[i];
         }
      }
   }

   e_ret_val = hal_get_decoder_status(&x_decoder_complete_status);
   if (ePLAYER_HEALTH_SUCCESS == e_ret_val)
   {
      for (i = 0; i < MAX_NUMBER_OF_DECODERS; i++)
      {
         if ((HAL_PLAY_OUTPUT_MAX != x_decoder_complete_status.x_decoder_status[i].output) &&
             (true == x_decoder_complete_status.x_decoder_status[i].success))
         {
            e_ret_val = error_detection_add_new_workload((ERROR_DETECTION_WORKLOAD*)(&x_decoder_complete_status.x_decoder_status[i]));
            if (ePLAYER_HEALTH_SUCCESS != e_ret_val)
            {
               LOG_ERROR("%s(): Failed to add the workload to the queue", __func__);
            }
         }
      }
   }

   return e_ret_val;
}

/**
 *  \brief Decoder monitor worker thread task. Continuously monitors active decoders at
 *         regular intervals by calling the decoder monitor function and sleeping between iterations.
 *
 *  \param p_arg  Not used
 *
 *  \return void* - Not used
 *
 *  \author Rakesh Ramesh
 */
static void* error_detection_decoder_monitor_worker_thread(void *p_arg)
{
   while (true)
   {
      (void)error_detection_decoder_monitor();
      sleep(ERROR_DETECTION_INTERVAL_SEC);
   }
   return NULL;
}

/**
 *  \brief Starts the decoder monitor thread.
 *
 *  \param None
 *
 *  \return void
 *
 *  \author Rakesh Ramesh
 */
void error_detection_start_decoder_monitor(void)
{
   pthread_t      tid;

   if (0 == pthread_create(&tid, NULL, error_detection_decoder_monitor_worker_thread, NULL))
   {
      pthread_detach(tid);
   }
   else
   {
      LOG_ERROR("%s(): error detection thread creation failed", __func__);
   }
}

/**
 *  \brief Handles the expiration of wait time for a decoder output by clearing its monitoring state.
 *
 *  \param output  The HAL play output identifier for the decoder
 *
 *  \return void
 *
 *  \author Rakesh Ramesh
 */
static void error_detection_handle_wait_expired(const HAL_PLAY_OUTPUT output)
{
   int player_id = 0;
   PLAYER_HEALTH_ERROR_E e_ret_val = ePLAYER_HEALTH_FAILURE;

   player_id = state_get_player_id(output);
   if (0 < player_id)
   {
      e_ret_val = state_clear_monitoring(player_id);
      if (ePLAYER_HEALTH_SUCCESS != e_ret_val)
      {
         LOG_ERROR("%s(): Failed to clear monitoring for decoder %d", __func__, output);
      }
      else
      {
         LOG_0("%s(): cleared monitoring for decoder %d", __func__, output);
      }
   }
}
