/*
 *  Copyright (c) 2006 elupus (Joakim Plate)
 *  Copyright (C) 2006-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */
#include "UPnPPlayer.h"

#include "ServiceBroker.h"
#include "ThumbLoader.h"
#include "UPnP.h"
#include "UPnPInternal.h"
#include "cores/DataCacheCore.h"
#include "cores/PlayerOpenPublication.h"
#include "dialogs/GUIDialogBusy.h"
#include "input/actions/Action.h"
#include "input/actions/ActionIDs.h"
#include "messaging/helpers/DialogHelper.h"
#include "music/MusicFileItemClassify.h"
#include "music/MusicThumbLoader.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/Event.h"
#include "utils/StringUtils.h"
#include "utils/TimeUtils.h"
#include "utils/log.h"
#include "video/VideoFileItemClassify.h"
#include "video/VideoThumbLoader.h"

#include <mutex>
#include <utility>

#include <Platinum/Source/Devices/MediaRenderer/PltMediaController.h>
#include <Platinum/Source/Devices/MediaServer/PltDidl.h>
#include <Platinum/Source/Platinum/Platinum.h>

using namespace KODI::MESSAGING;
using namespace KODI;

using KODI::MESSAGING::HELPERS::DialogResponse;
using namespace std::chrono_literals;

NPT_SET_LOCAL_LOGGER("xbmc.upnp.player")

namespace UPNP
{

class CUPnPPlayerController : public PLT_MediaControllerDelegate
{
public:
  CUPnPPlayerController(PLT_MediaController* control,
                        PLT_DeviceDataReference& device,
                        IPlayerCallback& callback)
    : m_control(control),
      m_transport(NULL),
      m_device(device),
      m_callback(callback),
      m_posinfo({}),
      m_logger(CServiceBroker::GetLogging().GetLogger("CUPnPPlayerController"))
  {
    m_device->FindServiceByType("urn:schemas-upnp-org:service:AVTransport:1", m_transport);
  }

  void OnSetAVTransportURIResult(NPT_Result res,
                                 PLT_DeviceDataReference& device,
                                 void* userdata) override
  {
    if (NPT_FAILED(res))
      m_logger->error("OnSetAVTransportURIResult failed");
    m_resstatus = res;
    m_resevent.Set();
  }

  void OnPlayResult(NPT_Result res, PLT_DeviceDataReference& device, void* userdata) override
  {
    if (NPT_FAILED(res))
      m_logger->error("OnPlayResult failed");
    m_resstatus = res;
    m_resevent.Set();
  }

  void OnStopResult(NPT_Result res, PLT_DeviceDataReference& device, void* userdata) override
  {
    if (NPT_FAILED(res))
      m_logger->error("OnStopResult failed");
    m_resstatus = res;
    m_resevent.Set();
  }

  NPT_String GetTransportState() const
  {
    std::unique_lock lock(m_section);
    return m_trainfo.cur_transport_state;
  }

  NPT_String GetTransportStatus() const
  {
    std::unique_lock lock(m_section);
    return m_trainfo.cur_transport_status;
  }

  void OnGetMediaInfoResult(NPT_Result res,
                            PLT_DeviceDataReference& device,
                            PLT_MediaInfo* info,
                            void* userdata) override
  {
    if (NPT_FAILED(res) || info == NULL)
      m_logger->error("OnGetMediaInfoResult failed");
  }

  void OnGetTransportInfoResult(NPT_Result res,
                                PLT_DeviceDataReference& device,
                                PLT_TransportInfo* info,
                                void* userdata) override
  {
    std::unique_lock lock(m_section);

    if (NPT_FAILED(res) || info == nullptr)
    {
      m_logger->error("OnGetTransportInfoResult failed");
      m_trainfo.cur_speed = "0";
      m_trainfo.cur_transport_state = "STOPPED";
      m_trainfo.cur_transport_status = "ERROR_OCCURED";
    }
    else
      m_trainfo = *info;
    m_traevnt.Set();
  }

  void UpdatePositionInfo()
  {
    if (m_postime == 0 || m_postime > CTimeUtils::GetFrameTime())
      return;

    m_control->GetTransportInfo(m_device, m_instance, this);
    m_control->GetPositionInfo(m_device, m_instance, this);
    m_postime = 0;
  }

  void OnGetPositionInfoResult(NPT_Result res,
                               PLT_DeviceDataReference& device,
                               PLT_PositionInfo* info,
                               void* userdata) override
  {
    std::unique_lock lock(m_section);

    if (NPT_FAILED(res) || info == NULL)
    {
      m_logger->error("OnGetMediaInfoResult failed");
      m_posinfo = PLT_PositionInfo();
    }
    else
      m_posinfo = *info;
    m_postime = CTimeUtils::GetFrameTime() + 500;
    m_posevnt.Set();
  }

  ~CUPnPPlayerController() override = default;

  PLT_MediaController* m_control;
  PLT_Service* m_transport;
  PLT_DeviceDataReference m_device;
  NPT_UInt32 m_instance = 0;
  IPlayerCallback& m_callback;

  NPT_Result m_resstatus;
  CEvent m_resevent;

  unsigned int m_postime = 0;

  CEvent m_posevnt;
  PLT_PositionInfo m_posinfo;

  CEvent m_traevnt;
  PLT_TransportInfo m_trainfo;

private:
  mutable CCriticalSection m_section;
  Logger m_logger;
};

CUPnPPlayer::CUPnPPlayer(IPlayerCallback& callback, const char* uuid)
  : IPlayer(callback),
    CThread("UPnPPlayer"),
    m_logger(CServiceBroker::GetLogging().GetLogger(StringUtils::Format("CUPnPPlayer[{}]", uuid)))
{
  m_control = CUPnP::GetInstance()->m_MediaController;

  PLT_DeviceDataReference device;
  if (NPT_SUCCEEDED(m_control->FindRenderer(uuid, device)))
  {
    m_delegate = std::make_unique<CUPnPPlayerController>(m_control, device, callback);
    CUPnP::RegisterUserdata(m_delegate.get());
  }
  else
    m_logger->error("couldn't find device as {}", uuid);
}

CUPnPPlayer::~CUPnPPlayer()
{
  CloseFile();
  CUPnP::UnregisterUserdata(m_delegate.get());
}

static NPT_Result WaitOnEvent(CEvent& event, XbmcThreads::EndTime<>& timeout)
{
  if (event.Wait(0ms))
    return NPT_SUCCESS;

  if (!CGUIDialogBusy::WaitOnEvent(event))
    return NPT_FAILURE;

  return NPT_SUCCESS;
}

int CUPnPPlayer::PlayFile(const CFileItem& file,
                          const CPlayerOptions& options,
                          XbmcThreads::EndTime<>& timeout)
{
  CFileItem item(file);
  NPT_Reference<CThumbLoader> thumb_loader;
  NPT_Reference<PLT_MediaObject> obj;
  NPT_String path(file.GetPath().c_str());
  NPT_String tmp, resource;
  EMediaControllerQuirks quirks = EMEDIACONTROLLERQUIRKS_NONE;

  NPT_CHECK_POINTER_LABEL_SEVERE(m_delegate, failed);

  if (VIDEO::IsVideoDb(file))
    thumb_loader = NPT_Reference<CThumbLoader>(new CVideoThumbLoader());
  else if (MUSIC::IsMusicDb(item))
    thumb_loader = NPT_Reference<CThumbLoader>(new CMusicThumbLoader());

  obj = BuildObject(item, path, false, thumb_loader, NULL, CUPnP::GetServer(), UPnPPlayer);
  if (obj.IsNull())
    goto failed;

  NPT_CHECK_LABEL_SEVERE(PLT_Didl::ToDidl(*obj, "", tmp), failed_todidl);
  tmp.Insert(didl_header, 0);
  tmp.Append(didl_footer);

  quirks = GetMediaControllerQuirks(m_delegate->m_device.AsPointer());
  if (quirks & EMEDIACONTROLLERQUIRKS_X_MKV)
  {
    for (NPT_Cardinal i = 0; i < obj->m_Resources.GetItemCount(); i++)
    {
      if (obj->m_Resources[i].m_ProtocolInfo.GetContentType().Compare("video/x-matroska") == 0)
      {
        m_logger->debug("PlayFile({}): applying video/x-mkv quirk", file.GetPath());
        NPT_String protocolInfo = obj->m_Resources[i].m_ProtocolInfo.ToString();
        protocolInfo.Replace(":video/x-matroska:", ":video/x-mkv:");
        obj->m_Resources[i].m_ProtocolInfo = PLT_ProtocolInfo(protocolInfo);
      }
    }
  }

  /* The resource uri's are stored in the Didl. We must choose the best resource
   * for the playback device */
  NPT_Cardinal res_index;
  NPT_CHECK_LABEL_SEVERE(m_control->FindBestResource(m_delegate->m_device, *obj, res_index),
                         failed_findbestresource);

  // get the transport info to evaluate the TransportState to be able to
  // determine whether we first need to call Stop()
  timeout.Set(timeout.GetInitialTimeoutValue());
  NPT_CHECK_LABEL_SEVERE(
      m_control->GetTransportInfo(m_delegate->m_device, m_delegate->m_instance, m_delegate.get()),
      failed_gettransportinfo);
  NPT_CHECK_LABEL_SEVERE(WaitOnEvent(m_delegate->m_traevnt, timeout), failed_gettransportinfo);

  if (m_delegate->m_trainfo.cur_transport_state != "NO_MEDIA_PRESENT" &&
      m_delegate->m_trainfo.cur_transport_state != "STOPPED")
  {
    timeout.Set(timeout.GetInitialTimeoutValue());
    NPT_CHECK_LABEL_SEVERE(
        m_control->Stop(m_delegate->m_device, m_delegate->m_instance, m_delegate.get()),
        failed_stop);
    NPT_CHECK_LABEL_SEVERE(WaitOnEvent(m_delegate->m_resevent, timeout), failed_stop);
    NPT_CHECK_LABEL_SEVERE(m_delegate->m_resstatus, failed_stop);
  }

  timeout.Set(timeout.GetInitialTimeoutValue());
  NPT_CHECK_LABEL_SEVERE(m_control->SetAVTransportURI(m_delegate->m_device, m_delegate->m_instance,
                                                      obj->m_Resources[res_index].m_Uri,
                                                      (const char*)tmp, m_delegate.get()),
                         failed_setavtransporturi);
  NPT_CHECK_LABEL_SEVERE(WaitOnEvent(m_delegate->m_resevent, timeout), failed_setavtransporturi);
  NPT_CHECK_LABEL_SEVERE(m_delegate->m_resstatus, failed_setavtransporturi);

  timeout.Set(timeout.GetInitialTimeoutValue());
  NPT_CHECK_LABEL_SEVERE(
      m_control->Play(m_delegate->m_device, m_delegate->m_instance, "1", m_delegate.get()),
      failed_play);
  NPT_CHECK_LABEL_SEVERE(WaitOnEvent(m_delegate->m_resevent, timeout), failed_play);
  NPT_CHECK_LABEL_SEVERE(m_delegate->m_resstatus, failed_play);

  /* wait for PLAYING state */
  timeout.Set(timeout.GetInitialTimeoutValue());
  do
  {
    NPT_CHECK_LABEL_SEVERE(
        m_control->GetTransportInfo(m_delegate->m_device, m_delegate->m_instance, m_delegate.get()),
        failed_waitplaying);

    const NPT_String transportStatus = m_delegate->GetTransportStatus();
    const NPT_String transportState = m_delegate->GetTransportState();
    if (transportState == "PLAYING" || transportState == "PAUSED_PLAYBACK")
    {
      break;
    }
    if (transportState == "STOPPED" && transportStatus != "OK")
    {
      m_logger->error("OpenFile({}): remote player signalled error", file.GetPath());
      return NPT_FAILURE;
    }

    NPT_CHECK_LABEL_SEVERE(WaitOnEvent(m_delegate->m_traevnt, timeout), failed_waitplaying);

  } while (!timeout.IsTimePast());

  if (options.starttime > 0)
  {
    /* many upnp units won't load file properly until after play (including xbmc) */
    NPT_CHECK_LABEL(m_control->Seek(m_delegate->m_device, m_delegate->m_instance, "REL_TIME",
                                    PLT_Didl::FormatTimeStamp((NPT_UInt32)options.starttime),
                                    m_delegate.get()),
                    failed_seek);
  }

  return NPT_SUCCESS;
failed_todidl:
  m_logger->error("PlayFile({}) failed to serialize item into DIDL-Lite", file.GetPath());
  return NPT_FAILURE;
failed_findbestresource:
  m_logger->error("PlayFile({}) failed to find a matching resource", file.GetPath());
  return NPT_FAILURE;
failed_gettransportinfo:
  m_logger->error("PlayFile({}): call to GetTransportInfo failed", file.GetPath());
  return NPT_FAILURE;
failed_stop:
  m_logger->error("PlayFile({}) failed to stop current playback", file.GetPath());
  return NPT_FAILURE;
failed_setavtransporturi:
  m_logger->error("PlayFile({}) failed to set the playback URI", file.GetPath());
  return NPT_FAILURE;
failed_play:
  m_logger->error("PlayFile({}) failed to start playback", file.GetPath());
  return NPT_FAILURE;
failed_waitplaying:
  m_logger->error("PlayFile({}) failed to wait for PLAYING state", file.GetPath());
  return NPT_FAILURE;
failed_seek:
  m_logger->error("PlayFile({}) failed to seek to start offset", file.GetPath());
  return NPT_FAILURE;
failed:
  m_logger->error("PlayFile({}) failed", file.GetPath());
  return NPT_FAILURE;
}

bool CUPnPPlayer::OpenFile(const CFileItem& file, const CPlayerOptions& options)
{
  XbmcThreads::EndTime<> timeout(10s);

  /* if no path we want to attach to a already playing player */
  if (file.GetPath().empty())
  {
    NPT_CHECK_LABEL_SEVERE(
        m_control->GetTransportInfo(m_delegate->m_device, m_delegate->m_instance, m_delegate.get()),
        failed);

    NPT_CHECK_LABEL_SEVERE(WaitOnEvent(m_delegate->m_traevnt, timeout), failed);

    /* make sure the attached player is actually playing */
    const NPT_String transportState = m_delegate->GetTransportState();
    if (transportState != "PLAYING" && transportState != "PAUSED_PLAYBACK")
    {
      goto failed;
    }
  }
  else
    NPT_CHECK_LABEL_SEVERE(PlayFile(file, options, timeout), failed);

  if (!KODI::PLAYER::PrepareOpenAndPublishStarted(
          file, !file.GetPath().empty(),
          [&]
          {
            const bool started = NPT_SUCCEEDED(m_control->GetPositionInfo(
                m_delegate->m_device, m_delegate->m_instance, m_delegate.get()));
            if (!started)
              m_logger->warn("OpenFile({}): failed to request initial position info",
                             file.GetPath());
            return started;
          },
          [&]
          {
            const bool started = NPT_SUCCEEDED(m_control->GetMediaInfo(
                m_delegate->m_device, m_delegate->m_instance, m_delegate.get()));
            if (!started)
              m_logger->warn("OpenFile({}): failed to request initial media info", file.GetPath());
            return started;
          },
          [&] { return StopRemotePlayback(); }, [&] { return VerifyRemotePlaybackStopped(); },
          [&](const CFileItem& callbackFile)
          {
            m_stopremote = true;
            SetCallbackFile(callbackFile);

            if (VIDEO::IsVideo(callbackFile))
              m_hasVideo = true;
            else if (MUSIC::IsAudio(callbackFile))
              m_hasAudio = true;
          },
          [&](const CFileItem& callbackFile) { m_callback.OnPlayBackStarted(callbackFile); },
          [&](const CFileItem& callbackFile) { m_callback.OnAVStarted(callbackFile); }))
  {
    goto failed;
  }

  if (!IsRunning())
    Create();

  m_updateTimer.Set(0ms);

  return true;
failed:
  m_logger->error("OpenFile({}) failed to open file", file.GetPath());
  return false;
}

bool CUPnPPlayer::StopRemotePlayback()
{
  if (m_control == nullptr || !m_delegate)
  {
    m_logger->error("OpenFile rollback could not access the remote renderer");
    return false;
  }

  m_delegate->m_resevent.Reset();
  m_delegate->m_resstatus = NPT_FAILURE;
  if (NPT_FAILED(m_control->Stop(m_delegate->m_device, m_delegate->m_instance, m_delegate.get())))
  {
    m_logger->error("OpenFile rollback failed to issue Stop");
    return false;
  }
  if (!m_delegate->m_resevent.Wait(10s))
  {
    m_logger->error("OpenFile rollback timed out waiting for Stop");
    return false;
  }
  if (NPT_FAILED(m_delegate->m_resstatus))
  {
    m_logger->error("OpenFile rollback received a failed Stop response");
    return false;
  }
  return true;
}

bool CUPnPPlayer::VerifyRemotePlaybackStopped()
{
  if (m_control == nullptr || !m_delegate)
  {
    m_logger->error("OpenFile rollback could not verify the remote renderer");
    return false;
  }

  m_delegate->m_traevnt.Reset();
  if (NPT_FAILED(m_control->GetTransportInfo(m_delegate->m_device, m_delegate->m_instance,
                                             m_delegate.get())))
  {
    m_logger->error("OpenFile rollback failed to request transport state");
    return false;
  }
  if (!m_delegate->m_traevnt.Wait(10s))
  {
    m_logger->error("OpenFile rollback timed out waiting for transport state");
    return false;
  }

  const NPT_String transportState = m_delegate->GetTransportState();
  const NPT_String transportStatus = m_delegate->GetTransportStatus();
  const bool stopped = transportState == "STOPPED" || transportState == "NO_MEDIA_PRESENT";
  if (!stopped || transportStatus == "ERROR_OCCURED")
  {
    m_logger->error("OpenFile rollback could not verify a stopped remote renderer");
    return false;
  }
  return true;
}

bool CUPnPPlayer::QueueNextFile(const CFileItem& file)
{
  CFileItem item(file);
  NPT_Reference<CThumbLoader> thumb_loader;
  NPT_Reference<PLT_MediaObject> obj;
  NPT_String path(file.GetPath().c_str());
  NPT_String tmp;

  if (VIDEO::IsVideoDb(file))
    thumb_loader = NPT_Reference<CThumbLoader>(new CVideoThumbLoader());
  else if (MUSIC::IsMusicDb(item))
    thumb_loader = NPT_Reference<CThumbLoader>(new CMusicThumbLoader());

  obj = BuildObject(item, path, false, thumb_loader, NULL, CUPnP::GetServer(), UPnPPlayer);
  if (!obj.IsNull())
  {
    NPT_CHECK_LABEL_SEVERE(PLT_Didl::ToDidl(*obj, "", tmp), failed);
    tmp.Insert(didl_header, 0);
    tmp.Append(didl_footer);
  }

  NPT_CHECK_LABEL_WARNING(
      m_control->SetNextAVTransportURI(m_delegate->m_device, m_delegate->m_instance,
                                       file.GetPath().c_str(), (const char*)tmp, m_delegate.get()),
      failed);
  if (!m_delegate->m_resevent.Wait(10000ms))
    goto failed;
  NPT_CHECK_LABEL_WARNING(m_delegate->m_resstatus, failed);
  return true;

failed:
  m_logger->error("QueueNextFile({}) failed to queue file", file.GetPath());
  return false;
}

bool CUPnPPlayer::CloseFile(bool reopen)
{
  NPT_CHECK_POINTER_LABEL_SEVERE(m_delegate, failed);
  if (m_stopremote)
  {
    NPT_CHECK_LABEL(m_control->Stop(m_delegate->m_device, m_delegate->m_instance, m_delegate.get()),
                    failed);
    if (!m_delegate->m_resevent.Wait(10000ms))
      goto failed;
    NPT_CHECK_LABEL(m_delegate->m_resstatus, failed);
  }

  if (auto callbackFile = TakeCallbackFile())
    m_callback.OnPlayBackStoppedWithItem(*callbackFile);
  StopThread(true);
  CServiceBroker::GetDataCacheCore().Reset();
  return true;
failed:
  m_logger->error("CloseFile - unable to stop playback");
  CServiceBroker::GetDataCacheCore().Reset();
  return false;
}

void CUPnPPlayer::Pause()
{
  if (IsPaused())
  {
    NPT_CHECK_LABEL(
        m_control->Play(m_delegate->m_device, m_delegate->m_instance, "1", m_delegate.get()),
        failed);
    CDataCacheCore::GetInstance().SetSpeed(1.0, 1.0);
    if (auto callbackFile = GetCallbackFile())
      m_callback.OnPlayBackResumedWithItem(*callbackFile);
  }
  else
  {
    NPT_CHECK_LABEL(
        m_control->Pause(m_delegate->m_device, m_delegate->m_instance, m_delegate.get()), failed);
    CDataCacheCore::GetInstance().SetSpeed(1.0, 0.0);
    if (auto callbackFile = GetCallbackFile())
      m_callback.OnPlayBackPausedWithItem(*callbackFile);
  }

  return;
failed:
  m_logger->error("CloseFile - unable to pause/unpause playback");
}

void CUPnPPlayer::SeekTime(int64_t ms)
{
  NPT_CHECK_LABEL(m_control->Seek(m_delegate->m_device, m_delegate->m_instance, "REL_TIME",
                                  PLT_Didl::FormatTimeStamp((NPT_UInt32)(ms / 1000)),
                                  m_delegate.get()),
                  failed);

  CDataCacheCore::GetInstance().SeekFinished(0);
  return;
failed:
  m_logger->error("SeekTime - unable to seek playback");
}

float CUPnPPlayer::GetPercentage()
{
  int64_t tot = GetTotalTime();
  if (tot)
    return 100.0f * GetTime() / tot;
  else
    return 0.0f;
}

void CUPnPPlayer::SeekPercentage(float percent)
{
  int64_t tot = GetTotalTime();
  if (tot)
    SeekTime((int64_t)(tot * percent / 100));
}

void CUPnPPlayer::Seek(bool bPlus, bool bLargeStep, bool bChapterOverride)
{
}

void CUPnPPlayer::Process()
{
  while (!m_bStop)
  {
    NPT_CHECK_POINTER_LABEL_SEVERE(m_delegate, failed);
    m_delegate->UpdatePositionInfo();

    if (auto callbackFile = GetCallbackFile())
    {
      // Update player times
      CDataCacheCore& dataCacheCore = CDataCacheCore::GetInstance();
      if (m_updateTimer.IsTimePast())
      {
        dataCacheCore.SetPlayTimes(0, GetTime(), 0, GetTotalTime());
        m_updateTimer.Set(500ms);
      }

      // Player may be paused or resumed from the target player, state needs to be synchronized to data cache core.
      if (IsPaused() && dataCacheCore.GetSpeed() > 0.0f)
      {
        m_callback.OnPlayBackPausedWithItem(*callbackFile);
        dataCacheCore.SetSpeed(1.0, 0.0);
      }
      else if (!IsPaused() && dataCacheCore.GetSpeed() == 0.0f)
      {
        m_callback.OnPlayBackResumedWithItem(*callbackFile);
        dataCacheCore.SetSpeed(1.0, 1.0);
      }

      if (m_delegate->GetTransportState() == "STOPPED")
      {
        m_logger->info("Transport state flagged as STOPPED. Triggering OnPlayBackEnded.");
        if (auto callbackFile = TakeCallbackFile())
          m_callback.OnPlayBackEndedWithItem(*callbackFile);
      }
    }
  }
failed:
  CloseFile();
}

bool CUPnPPlayer::IsPlaying() const
{
  NPT_CHECK_POINTER_LABEL_SEVERE(m_delegate, failed);
  return m_delegate->GetTransportState() != "STOPPED";
failed:
  return false;
}

bool CUPnPPlayer::IsPaused() const
{
  NPT_CHECK_POINTER_LABEL_SEVERE(m_delegate, failed);
  return m_delegate->GetTransportState() == "PAUSED_PLAYBACK";
failed:
  return false;
}

void CUPnPPlayer::SetVolume(float volume)
{
  if (!CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
          CSettings::SETTING_SERVICES_UPNPPLAYERVOLUMESYNC))
  {
    return;
  }

  NPT_CHECK_POINTER_LABEL_SEVERE(m_delegate, failed);
  NPT_CHECK_LABEL(m_control->SetVolume(m_delegate->m_device, m_delegate->m_instance, "Master",
                                       (int)(volume * 100), m_delegate.get()),
                  failed);
  return;
failed:
  m_logger->error("- unable to set volume");
}

int64_t CUPnPPlayer::GetTime()
{
  NPT_CHECK_POINTER_LABEL_SEVERE(m_delegate, failed);
  return m_delegate->m_posinfo.rel_time.ToMillis();
failed:
  return 0;
}

int64_t CUPnPPlayer::GetTotalTime()
{
  NPT_CHECK_POINTER_LABEL_SEVERE(m_delegate, failed);
  return m_delegate->m_posinfo.track_duration.ToMillis();
failed:
  return 0;
};

bool CUPnPPlayer::OnAction(const CAction& action)
{
  switch (action.GetID())
  {
    case ACTION_STOP:
      if (IsPlaying())
      {
        //stop on remote system
        m_stopremote = HELPERS::ShowYesNoDialogText(37022, 37023) == DialogResponse::CHOICE_YES;

        return false; /* let normal code handle the action */
      }
      [[fallthrough]];
    default:
      return false;
  }
}

void CUPnPPlayer::SetSpeed(float speed)
{
  if (IsPaused() && speed == 1.0f)
  {
    NPT_CHECK_LABEL(
        m_control->Play(m_delegate->m_device, m_delegate->m_instance, "1", m_delegate.get()),
        failed);
    if (auto callbackFile = GetCallbackFile())
      m_callback.OnPlayBackResumedWithItem(*callbackFile);
    CDataCacheCore::GetInstance().SetSpeed(1.0, 1.0);
  }
  return;
failed:
  m_logger->error("- unable to set speed");
}

void CUPnPPlayer::OnExit()
{
  if (auto callbackFile = TakeCallbackFile())
    m_callback.OnPlayBackEndedWithItem(*callbackFile);
}

void CUPnPPlayer::SetCallbackFile(const CFileItem& file)
{
  std::lock_guard<std::mutex> lock(m_callbackFileMutex);
  m_callbackFileItem = std::make_unique<CFileItem>(file);
}

std::unique_ptr<CFileItem> CUPnPPlayer::GetCallbackFile() const
{
  std::lock_guard<std::mutex> lock(m_callbackFileMutex);
  return m_callbackFileItem ? std::make_unique<CFileItem>(*m_callbackFileItem) : nullptr;
}

std::unique_ptr<CFileItem> CUPnPPlayer::TakeCallbackFile()
{
  std::lock_guard<std::mutex> lock(m_callbackFileMutex);
  return std::move(m_callbackFileItem);
}

} /* namespace UPNP */
