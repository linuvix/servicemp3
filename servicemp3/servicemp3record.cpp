#include <servicemp3record.h>
#include <lib/base/eerror.h>
#include <lib/dvb/epgcache.h>
#include <lib/dvb/metaparser.h>
#include <lib/base/httpstream.h>
#include <lib/base/nconfig.h>
#include <lib/nav/core.h>

#include <gst/gst.h>
#include <gst/pbutils/missing-plugins.h>

#include <fstream>

#define HTTP_TIMEOUT 120

static std::string recordingBaseName(const std::string &filename)
{
	size_t slash = filename.find_last_of('/');
	size_t dot = filename.find_last_of('.');
	if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
		return filename;
	return filename.substr(0, dot);
}

static void copyRecordingSidecar(const std::string &source, const std::string &destination)
{
	std::ifstream src(source.c_str(), std::ios::binary);
	if (!src)
		return;

	std::ofstream dst(destination.c_str(), std::ios::binary);
	if (dst)
		dst << src.rdbuf();
}

static std::string recordingSegmentFilename(const std::string &originalFilename, unsigned long long segmentNumber)
{
	const std::string base = recordingBaseName(originalFilename);
	const std::string extension = originalFilename.substr(base.length());
	gchar suffix[32];
	g_snprintf(suffix, sizeof(suffix), "_%03llu", segmentNumber);
	return base + suffix + extension;
}

DEFINE_REF(eServiceMP3Record);

/* A restarted source starts its byte segment at zero. Keep the filesink
 * writing at the current file position so a reconnect appends instead of
 * overwriting the beginning of the recording. */
static GstPadProbeReturn appendSegmentProbe(GstPad *pad, GstPadProbeInfo *info, gpointer)
{
	GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
	if (!event || GST_EVENT_TYPE(event) != GST_EVENT_SEGMENT)
		return GST_PAD_PROBE_OK;

	const GstSegment *segment = NULL;
	gint64 written = 0;
	gst_event_parse_segment(event, &segment);
	if (!segment || segment->format != GST_FORMAT_BYTES ||
		!gst_pad_query_position(pad, GST_FORMAT_BYTES, &written) ||
		written <= 0 || segment->start == (guint64)written)
		return GST_PAD_PROBE_OK;

	eDebug("[eServiceMP3Record] new source, continuing at byte %lld of the file", (long long)written);
	GstSegment appended;
	gst_segment_init(&appended, GST_FORMAT_BYTES);
	appended.start = appended.time = appended.position = (guint64)written;
	GstEvent *replacement = gst_event_new_segment(&appended);
	gst_event_set_seqnum(replacement, gst_event_get_seqnum(event));
	gst_event_unref(event);
	GST_PAD_PROBE_INFO_DATA(info) = replacement;
	return GST_PAD_PROBE_OK;
}

eServiceMP3Record::eServiceMP3Record(const eServiceReference &ref):
	m_ref(ref),
	m_pump(eApp, 1)
{
	m_state = stateIdle;
	m_error = 0;
	m_simulate = false;
	m_recording_pipeline = 0;
	m_source = 0;
	m_segment_number = 0;
	m_mux = 0;
	m_sink = 0;
	m_recording_mode = modeUnset;
	m_reconnect_attempts = 0;
	m_reconnect_pending = false;
	m_reconnect_timer = eTimer::create(eApp);
	CONNECT(m_reconnect_timer->timeout, eServiceMP3Record::reconnectRecording);
	m_useragent = "Enigma2 Mediaplayer";
	m_extra_headers = "";

	CONNECT(m_pump.recv_msg, eServiceMP3Record::gstPoll);
	if (eConfigManager::getConfigBoolValue("config.mediaplayer.useAlternateUserAgent"))
		m_useragent = eConfigManager::getConfigValue("config.mediaplayer.alternateUserAgent");
	eDebug("[eMP3ServiceRecord] m_useragent=%s", m_useragent.c_str());
}

eServiceMP3Record::~eServiceMP3Record()
{
	if (m_reconnect_timer)
		m_reconnect_timer->stop();
	m_reconnect_pending = false;
	releaseRecordingPipeline();
}

RESULT eServiceMP3Record::prepare(const char *filename, time_t begTime, time_t endTime, int eit_event_id, const char *name, const char *descr, const char *tags, bool descramble, bool recordecm, int packetsize)
{
	eDebug("[eMP3ServiceRecord] prepare filename %s", filename);
	m_filename = filename;
	m_original_filename = m_filename;
	m_segment_number = 0;
	m_reconnect_attempts = 0;
	m_reconnect_pending = false;
	if (m_reconnect_timer)
		m_reconnect_timer->stop();

	if (m_state == stateIdle)
	{
		int ret = doPrepare();
		if (!ret)
		{
			eDVBMetaParser meta;
			std::string service_data;

			meta.m_time_create = begTime;
			meta.m_ref = eServiceReferenceDVB(m_ref.toString());
			meta.m_data_ok = 1;
			meta.m_service_data = service_data;
			if (name)
				meta.m_name = name;
			if (descr)
				meta.m_description = descr;
			if (tags)
				meta.m_tags = tags;
			meta.m_scrambled = recordecm; /* assume we will record scrambled data, when ecm will be included in the recording */
			ret = meta.updateMeta(m_filename.c_str()) ? -255 : 0;
			if (!ret)
			{
				// EIT sidecars use the recording basename, regardless of extension.
				std::string fname = recordingBaseName(m_filename);
				fname += ".eit";
				eEPGCache::getInstance()->saveEventToFile(fname.c_str(), m_ref, eit_event_id, begTime, endTime);
				m_state = statePrepared;
			}
			else
			{
				// doPrepare() has already allocated the pipeline; do not leave
				// it behind if metadata creation fails.
				releaseRecordingPipeline();
			}
		}
		return ret;
	}
	return -1;
}

RESULT eServiceMP3Record::prepareStreaming(bool descramble, bool includeecm)
{
	return -1;
}

RESULT eServiceMP3Record::start(bool simulate)
{
	m_simulate = simulate;
	m_event((iRecordableService*)this, evStart);
	if (simulate)
		return 0;
	return doRecord();
}

RESULT eServiceMP3Record::stop()
{
	if (m_reconnect_timer)
		m_reconnect_timer->stop();
	m_reconnect_pending = false;
	if (!m_simulate)
		eDebug("[eMP3ServiceRecord] stop recording");
	if (m_state == stateRecording)
		gst_element_set_state(m_recording_pipeline, GST_STATE_NULL);
	else if (!m_simulate)
		eDebug("[eMP3ServiceRecord] stop was not recording");

	releaseRecordingPipeline();
	m_state = stateIdle;
	m_event((iRecordableService*)this, evRecordStopped);
	return 0;
}

void eServiceMP3Record::releaseRecordingPipeline()
{
	if (m_reconnect_timer)
		m_reconnect_timer->stop();
	m_reconnect_pending = false;
	if (!m_recording_pipeline)
	{
		m_source = 0;
		m_mux = 0;
		m_sink = 0;
		m_recording_mode = modeUnset;
		return;
	}

	// Detach callbacks carrying this before the pipeline is stopped or
	// destroyed. Queued bus messages are separately rejected by pipeline
	// ancestry in gstBusCall().
	if (m_source)
		g_signal_handlers_disconnect_by_data(m_source, this);

	GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(m_recording_pipeline));
	if (bus)
	{
		gst_bus_set_sync_handler(bus, NULL, NULL, NULL);
		gst_object_unref(bus);
	}

	GstStateChangeReturn stateChange = gst_element_set_state(m_recording_pipeline, GST_STATE_NULL);
	if (stateChange == GST_STATE_CHANGE_ASYNC)
	{
		stateChange = gst_element_get_state(m_recording_pipeline, NULL, NULL, 5 * GST_SECOND);
		if (stateChange == GST_STATE_CHANGE_ASYNC)
			eWarning("[eServiceMP3Record] timed out waiting for recording pipeline to stop");
	}
	gst_object_unref(GST_OBJECT(m_recording_pipeline));
	m_recording_pipeline = 0;
	m_source = 0;
	m_mux = 0;
	m_sink = 0;
	m_recording_mode = modeUnset;
}

int eServiceMP3Record::doPrepare()
{
	eDebug("[eMP3ServiceRecord] doPrepare");

	if (m_state == stateIdle)
	{
		eDebug("[eMP3ServiceRecord] stateIdle");
		gchar *uri;
		size_t pos = m_ref.path.find('#');
		std::string stream_uri;
		if (pos != std::string::npos && (m_ref.path.compare(0, 4, "http") == 0 || m_ref.path.compare(0, 4, "rtsp") == 0))
		{
			stream_uri = m_ref.path.substr(0, pos);
			m_extra_headers = m_ref.path.substr(pos + 1);

			pos = m_extra_headers.find("User-Agent=");
			if (pos != std::string::npos)
			{
				size_t hpos_start = pos + 11;
				size_t hpos_end = m_extra_headers.find('&', hpos_start);
				if (hpos_end != std::string::npos)
					m_useragent = m_extra_headers.substr(hpos_start, hpos_end - hpos_start);
				else
					m_useragent = m_extra_headers.substr(hpos_start);
			}
		}
		else
		{
			stream_uri = m_ref.path;
		}
		eDebug("[eMP3ServiceRecord] doPrepare uri=%s", stream_uri.c_str());
		uri = g_strdup_printf ("%s", stream_uri.c_str());

		m_recording_pipeline = gst_pipeline_new("recording-pipeline");
		m_source = gst_element_factory_make("uridecodebin", "uridec");
		m_sink = gst_element_factory_make("filesink", "fsink");
		// The muxer is optional for already-multiplexed containers, but is
		// required when uridecodebin exposes separate audio/video streams.
		m_mux = gst_element_factory_make("mpegtsmux", "tsmux");
		m_recording_mode = modeUnset;

		if (!m_recording_pipeline || !m_source || !m_sink)
		{
			eWarning("[eServiceMP3Record] unable to create GStreamer pipeline elements");
			if (m_source)
				gst_object_unref(m_source);
			if (m_sink)
				gst_object_unref(m_sink);
			if (m_mux)
				gst_object_unref(m_mux);
			if (m_recording_pipeline)
				gst_object_unref(m_recording_pipeline);
			m_source = 0;
			m_sink = 0;
			m_mux = 0;
			m_recording_pipeline = 0;
			g_free(uri);
			return -1;
		}

		// Only already-multiplexed MPEG-TS is written directly to the .ts file.
		// For every other input, keep autoplugging through container demuxers
		// (Matroska, QuickTime/MP4, AVI, FLV, ASF, etc.) and expose elementary
		// streams which this device's mpegtsmux advertises on its sink pads.
		// In particular, do not offer FLAC or AC4 here: the DM920's installed
		// mpegtsmux 1.28.10 does not advertise audio/x-flac or audio/x-ac4.
		// FFmpeg codec support is independent of GStreamer's muxer pad caps.
		std::string supportedCaps =
			"video/mpegts;"
			"video/mpeg,parsed=(boolean)true,mpegversion=(int){1,2,4},systemstream=(boolean)false;"
			"video/x-dirac;"
			"image/x-jpc,alignment=(string)frame;"
			"video/x-av1,stream-format=(string)obu-stream,alignment=(string)frame;"
			"video/x-h264,stream-format=(string)byte-stream,alignment=(string){au,nal};"
			"video/x-h265,stream-format=(string)byte-stream,alignment=(string){au,nal};"
			"video/x-h266,stream-format=(string)byte-stream,alignment=(string){au,nal};"
			"video/x-vp9;"
			"audio/mpeg,mpegversion=(int)1,parsed=(boolean)true;"
			"audio/mpeg,mpegversion=(int){2,4},framed=(boolean)true,stream-format=(string){adts,raw};"
			"audio/x-lpcm,width=(int){16,20,24},rate=(int){48000,96000},channels=(int)[1,8];"
			"audio/x-ac3,framed=(boolean)true;"
			"audio/x-dts,framed=(boolean)true;"
			"audio/x-opus;"
			"subpicture/x-dvb;"
			"application/x-teletext;"
			"meta/x-klv,parsed=(boolean)true;"
			"meta/x-id3,parsed=(boolean)true;"
			"meta/x-st-2038,alignment=(string)line";
		GstCaps *caps = gst_caps_from_string(supportedCaps.c_str());
		if (!caps)
		{
			gst_object_unref(m_source);
			gst_object_unref(m_sink);
			if (m_mux)
				gst_object_unref(m_mux);
			gst_object_unref(m_recording_pipeline);
			m_source = 0;
			m_sink = 0;
			m_mux = 0;
			m_recording_pipeline = 0;
			g_free(uri);
			return -1;
		}

		g_object_set(m_source, "uri", uri, "caps", caps, NULL);
		gst_caps_unref(caps);
		g_signal_connect(m_source, "notify::source", G_CALLBACK(handleUridecNotifySource), this);
		g_signal_connect(m_source, "pad-added", G_CALLBACK(handlePadAdded), this);
		g_signal_connect(m_source, "autoplug-continue", G_CALLBACK(handleAutoPlugCont), this);
		g_object_set(m_sink, "location", m_filename.c_str(), NULL);

		g_free(uri);
		gst_bin_add_many(GST_BIN(m_recording_pipeline), m_source, m_sink, NULL);
		if (m_mux)
			gst_bin_add(GST_BIN(m_recording_pipeline), m_mux);

		GstPad *sink_pad = gst_element_get_static_pad(m_sink, "sink");
		if (sink_pad)
		{
			gst_pad_add_probe(sink_pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, appendSegmentProbe, NULL, NULL);
			gst_object_unref(sink_pad);
		}

		GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(m_recording_pipeline));
		if (bus)
		{
			gst_bus_set_sync_handler(bus, gstBusSyncHandler, this, NULL);
			gst_object_unref(bus);
		}
	}
	return 0;
}

int eServiceMP3Record::doRecord()
{
	int err = doPrepare();
	if (err)
	{
		eDebug("[eMP3ServiceRecord] err");
		m_error = errMisconfiguration;
		m_event((iRecordableService*)this, evRecordFailed);
		return err;
	}

	if (!m_recording_pipeline || gst_element_set_state(m_recording_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
	{
		eWarning("[eMP3ServiceRecord] cannot set recording pipeline to PLAYING");
		m_error = errMisconfiguration;
		releaseRecordingPipeline();
		m_state = stateIdle;
		m_event((iRecordableService*)this, evRecordFailed);
		return -1;
	}

	eDebug("[eMP3ServiceRecord] recording");
	m_state = stateRecording;
	m_error = 0;
	m_event((iRecordableService*)this, evRecordRunning);
	return 0;
}

void eServiceMP3Record::gstPoll(ePtr<GstMessageContainer> const &msg)
{
	switch (msg->getType())
	{
		case 1:
		{
			GstMessage *gstmessage = *((GstMessageContainer*)msg);
			if (gstmessage)
			{
				gstBusCall(gstmessage);
			}
			break;
		}
		default:
			eDebug("[eMP3ServiceRecord] gstPoll error unknown message type");
	}
}

void eServiceMP3Record::sourceTimeout()
{
	eDebug("[eMP3ServiceRecord] sourceTimeout recording failed");
	m_event((iRecordableService*)this, evRecordFailed);
}

void eServiceMP3Record::restartRecordingFromEos()
{
	eDebug("[eMP3ServiceRecordMod] restartRecordingFromEos");
	// remove any .metaeit if there
	if(m_filename.find(".metaeit") != std::string::npos)
	{
		eDebug("[eMP3ServiceRecordMod] removing .metaeit from current filename=%s", m_filename.c_str());
		m_filename = m_filename.replace(m_filename.find(".metaeit"),8,"");
	}
	// Keep the original segment base in sync with the filename cleanup above.
	if (m_original_filename.find(".metaeit") != std::string::npos)
		m_original_filename = m_original_filename.replace(m_original_filename.find(".metaeit"),8,"");

	const std::string oldFilename = m_filename;
	if (m_original_filename.empty())
		m_original_filename = oldFilename;
	const std::string oldBaseName = recordingBaseName(oldFilename);
	++m_segment_number;
	const std::string newFilename = recordingSegmentFilename(m_original_filename, m_segment_number);
	const std::string newBaseName = recordingBaseName(newFilename);

	// EOS leaves the old pipeline allocated. Tear it down before doPrepare()
	// creates the next segment, otherwise every reconnect leaks a pipeline.
	releaseRecordingPipeline();

	m_filename = newFilename;
	eDebug("[eMP3ServiceRecordMod] current filename=%s", oldFilename.c_str());
	eDebug("[eMP3ServiceRecordMod] new filename=%s", m_filename.c_str());

	// Copy sidecars before starting the next segment so Enigma2 can find
	// the metadata as soon as the new recording file appears.
	copyRecordingSidecar(oldBaseName + ".eit", newBaseName + ".eit");
	copyRecordingSidecar(oldFilename + ".meta", m_filename + ".meta");

	m_state = stateIdle;
	start(false);

	eDebug("[eMP3ServiceRecordMod] ~restartRecordingFromEos");
}

void eServiceMP3Record::reconnectRecording()
{
	m_reconnect_pending = false;
	if (m_state != stateRecording)
		return;

	eWarning("[eServiceMP3Record] retrying network source (attempt %u)", m_reconnect_attempts);
	restartRecordingFromEos();
}

void eServiceMP3Record::gstBusCall(GstMessage *msg)
{
	if (!msg)
		return;
	ePtr<iRecordableService> ptr = this;
	gchar *sourceName;
	GstObject *source;
	source = GST_MESSAGE_SRC(msg);
	if (!GST_IS_OBJECT(source))
		return;
	sourceName = gst_object_get_name(source);

	// A message may already be queued when an EOS reconnect tears down its
	// pipeline. Ignore it unless it belongs to the currently active pipeline.
	GstObject *pipeline = m_recording_pipeline ? GST_OBJECT(m_recording_pipeline) : NULL;
	if (!pipeline || (source != pipeline && !gst_object_has_as_ancestor(source, pipeline)))
	{
		g_free(sourceName);
		return;
	}
	switch (GST_MESSAGE_TYPE (msg))
	{
		case GST_MESSAGE_EOS:
			if (m_state != stateRecording)
				break;
			eDebug("[eServiceMP3Record] gstBusCall eos event");
			if (m_recording_mode == modeUnset)
			{
				eWarning("[eServiceMP3Record] source reached EOS without a supported recording stream");
				m_error = errMisconfiguration;
				releaseRecordingPipeline();
				m_state = stateIdle;
				m_event((iRecordableService*)this, evRecordFailed);
				break;
			}
			{
				// EOS is normal completion for files and finite network media.
				// Restart network streams only when they are live or cannot be
				// identified as finite by duration, seeking support or file suffix.
				std::string uri = m_ref.path;
				size_t fragment = uri.find('#');
				if (fragment != std::string::npos)
					uri.erase(fragment);
				bool networkSource =
					g_ascii_strncasecmp(uri.c_str(), "http://", 7) == 0 ||
					g_ascii_strncasecmp(uri.c_str(), "https://", 8) == 0 ||
					g_ascii_strncasecmp(uri.c_str(), "rtsp://", 7) == 0 ||
					g_ascii_strncasecmp(uri.c_str(), "rtsps://", 8) == 0;
				bool liveSource = false;
				if (m_source)
				{
					GstElement *sourceElement = NULL;
					g_object_get(G_OBJECT(m_source), "source", &sourceElement, NULL);
					if (sourceElement)
					{
						GParamSpec *liveProperty = g_object_class_find_property(G_OBJECT_GET_CLASS(sourceElement), "is-live");
						if (liveProperty && G_IS_PARAM_SPEC_BOOLEAN(liveProperty))
							g_object_get(G_OBJECT(sourceElement), "is-live", &liveSource, NULL);
						gst_object_unref(sourceElement);
					}
				}
				// Some finite HTTP files do not report duration until late (or at all).
				// Recognise common finite-media suffixes so they are not restarted forever.
				std::string path = uri;
				size_t query = path.find('?');
				if (query != std::string::npos)
					path.erase(query);
				for (std::string::iterator it = path.begin(); it != path.end(); ++it)
					*it = (char)g_ascii_tolower(*it);
				const size_t slash = path.find_last_of("/");
				const size_t dot = path.find_last_of(".");
				const std::string extension = dot != std::string::npos &&
					(slash == std::string::npos || dot > slash) ? path.substr(dot) : "";
				bool finiteExtension =
					extension == ".mp4" || extension == ".m4v" || extension == ".mkv" ||
					extension == ".mov" || extension == ".avi" || extension == ".mp3" ||
					extension == ".aac" || extension == ".flac" || extension == ".webm" ||
					extension == ".wmv" || extension == ".wav" || extension == ".ogg" ||
					extension == ".m4a" || extension == ".mpg" || extension == ".mpeg";
				gint64 duration = -1;
				bool hasDuration = m_recording_pipeline &&
					gst_element_query_duration(m_recording_pipeline, GST_FORMAT_TIME, &duration) &&
					duration > 0;
				gboolean seekable = FALSE;
				gint64 seekStart = 0, seekEnd = -1;
				GstQuery *seekingQuery = gst_query_new_seeking(GST_FORMAT_TIME);
				bool hasSeekingInfo = m_recording_pipeline && seekingQuery &&
					gst_element_query(m_recording_pipeline, seekingQuery);
				if (hasSeekingInfo)
					gst_query_parse_seeking(seekingQuery, NULL, &seekable, &seekStart, &seekEnd);
				if (seekingQuery)
					gst_query_unref(seekingQuery);
				bool finiteSource = hasDuration || (hasSeekingInfo && seekable) || finiteExtension;
				if (networkSource && (liveSource || !finiteSource))
				{
					eDebug("[eServiceMP3Record] live/unknown-duration network source ended; starting next segment");
					restartRecordingFromEos();
				}
				else
				{
					eDebug("[eServiceMP3Record] finite source reached EOS; finishing recording");
					stop();
				}
			}
			break;
		case GST_MESSAGE_STATE_CHANGED:
		{
			if(GST_MESSAGE_SRC(msg) != GST_OBJECT(m_recording_pipeline))
				break;

			GstState old_state, new_state;
			gst_message_parse_state_changed(msg, &old_state, &new_state, NULL);

			if(old_state == new_state)
				break;

			eDebug("[eMP3ServiceRecord] gstBusCall state transition %s -> %s", gst_element_state_get_name(old_state), gst_element_state_get_name(new_state));
			break;
		}
		case GST_MESSAGE_ERROR:
		{
			gchar *debug = NULL;
			GError *err = NULL;
			gst_message_parse_error(msg, &err, &debug);
			eWarning("[eServiceMP3Record] GStreamer recording error from %s: %s%s%s%s",
				sourceName ? sourceName : "unknown",
				err ? err->message : "unknown error",
				debug ? " (debug: " : "",
				debug ? debug : "",
				debug ? ")" : "");
			if (debug)
				g_free(debug);
			if (err)
				g_error_free(err);

			if (m_state == stateRecording && !m_reconnect_pending)
			{
				// Retry only errors raised by a network source element. Decoder,
				// demuxer and muxer errors are configuration/content failures and
				// must not be hidden by repeatedly restarting the pipeline.
				std::string uri = m_ref.path;
				const size_t fragment = uri.find('#');
				if (fragment != std::string::npos)
					uri.erase(fragment);
				const bool networkUri =
					g_ascii_strncasecmp(uri.c_str(), "http://", 7) == 0 ||
					g_ascii_strncasecmp(uri.c_str(), "https://", 8) == 0 ||
					g_ascii_strncasecmp(uri.c_str(), "rtsp://", 7) == 0 ||
					g_ascii_strncasecmp(uri.c_str(), "rtsps://", 8) == 0;
				bool networkSourceError = false;
				if (networkUri && m_source && source != GST_OBJECT(m_source) &&
					gst_object_has_as_ancestor(source, GST_OBJECT(m_source)) && GST_IS_ELEMENT(source))
				{
					GstElementFactory *factory = gst_element_get_factory(GST_ELEMENT(source));
					if (factory)
					{
						const gchar *factoryName = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
						const size_t nameLength = factoryName ? strlen(factoryName) : 0;
						networkSourceError = nameLength >= 3 &&
							!strcmp(factoryName + nameLength - 3, "src");
					}
				}

				if (networkSourceError && m_reconnect_attempts < 3)
				{
					++m_reconnect_attempts;
					m_reconnect_pending = true;
					const int retryDelay = 2 << (m_reconnect_attempts - 1);
					eWarning("[eServiceMP3Record] transient network source error; retry %u/3 in %d seconds",
						m_reconnect_attempts, retryDelay);
					m_reconnect_timer->startLongTimer(retryDelay);
					// Stop the failed pipeline during backoff; the timer will
					// tear it down fully and create the next recording segment.
					gst_element_set_state(m_recording_pipeline, GST_STATE_NULL);
				}
				else
				{
					m_error = errMisconfiguration;
					releaseRecordingPipeline();
					m_state = stateIdle;
					m_event((iRecordableService*)this, evRecordFailed);
				}
			}
			break;
		}
		case GST_MESSAGE_ELEMENT:
		{
			const GstStructure *msgstruct = gst_message_get_structure(msg);
			if (msgstruct)
			{
				if (gst_is_missing_plugin_message(msg))
				{
					GstCaps *caps = NULL;
					gst_structure_get (msgstruct, "detail", GST_TYPE_CAPS, &caps, NULL);
					if (caps)
					{
						gchar *codec = gst_caps_to_string(caps);
						eDebug("[eServiceMP3Record] cannot record incompatible codecs %s", codec ? codec : "unknown");
						g_free(codec);
						gst_caps_unref(caps);
					}
				}
				else
				{
					const gchar *eventname = gst_structure_get_name(msgstruct);
					if (eventname)
					{
						if (!strcmp(eventname, "redirect"))
						{
							const char *uri = gst_structure_get_string(msgstruct, "new-location");
							if (uri && m_recording_pipeline && m_source && m_state == stateRecording)
							{
								eDebug("[eServiceMP3Record] redirecting recording source to %s", uri);
								g_object_set(G_OBJECT(m_source), "uri", uri, NULL);
							}
						}
					}
				}
			}
			break;
		}
		default:
			break;
	}
	g_free(sourceName);
}

void eServiceMP3Record::handleMessage(GstMessage *msg)
{
	if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_STATE_CHANGED && GST_MESSAGE_SRC(msg) != GST_OBJECT(m_recording_pipeline))
	{
		/*
		 * ignore verbose state change messages for all active elements;
		 * we only need to handle state-change events for the recording pipeline
		 */
		gst_message_unref(msg);
		return;
	}
	m_pump.send(new GstMessageContainer(1, msg, NULL, NULL));
}

GstBusSyncReply eServiceMP3Record::gstBusSyncHandler(GstBus *bus, GstMessage *message, gpointer user_data)
{
	eServiceMP3Record *_this = (eServiceMP3Record*)user_data;
	if (_this) _this->handleMessage(message);
	return GST_BUS_DROP;
}

void eServiceMP3Record::handleUridecNotifySource(GObject *object, GParamSpec *unused, gpointer user_data)
{
	GstElement *source = NULL;
	eServiceMP3Record *_this = (eServiceMP3Record*)user_data;
	if (!_this || !object)
		return;
	g_object_get(object, "source", &source, NULL);
	if (source)
	{
		if (g_object_class_find_property(G_OBJECT_GET_CLASS(source), "timeout") != 0)
		{
			GstElementFactory *factory = gst_element_get_factory(source);
			if (factory)
			{
				const gchar *sourcename = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
				if (!strcmp(sourcename, "souphttpsrc"))
				{
					g_object_set(G_OBJECT(source), "timeout", HTTP_TIMEOUT, NULL);
					if (g_object_class_find_property(G_OBJECT_GET_CLASS(source), "retries"))
						g_object_set(G_OBJECT(source), "retries", 20, NULL);
				}
			}
		}
		// Leave TLS certificate validation enabled. Disabling ssl-strict
		// makes HTTPS recordings vulnerable to interception.
		if (g_object_class_find_property(G_OBJECT_GET_CLASS(source), "user-agent") != 0 && !_this->m_useragent.empty())
		{
			g_object_set(G_OBJECT(source), "user-agent", _this->m_useragent.c_str(), NULL);
		}
		if (g_object_class_find_property(G_OBJECT_GET_CLASS(source), "extra-headers") != 0 && !_this->m_extra_headers.empty())
		{
			GstStructure *extras = gst_structure_new_empty("extras");
			size_t pos = 0;
			while (pos != std::string::npos)
			{
				std::string name, value;
				size_t start = pos;
				size_t len = std::string::npos;
				pos = _this->m_extra_headers.find('=', pos);
				if (pos != std::string::npos)
				{
					len = pos - start;
					pos++;
					name = _this->m_extra_headers.substr(start, len);
					start = pos;
					len = std::string::npos;
					pos = _this->m_extra_headers.find('&', pos);
					if (pos != std::string::npos)
					{
						len = pos - start;
						pos++;
					}
					value = _this->m_extra_headers.substr(start, len);
				}
				if (!name.empty() && !value.empty())
				{
					GValue header;
					eDebug("[eServiceMP3Record] handleUridecNotifySource setting extra-header '%s:%s'", name.c_str(), value.c_str());
					memset(&header, 0, sizeof(GValue));
					g_value_init(&header, G_TYPE_STRING);
					g_value_set_string(&header, value.c_str());
					gst_structure_set_value(extras, name.c_str(), &header);
					g_value_unset(&header);
				}
				else
				{
					eDebug("[eServiceMP3Record] handleUridecNotifySource invalid header format %s", _this->m_extra_headers.c_str());
					break;
				}
			}
			if (gst_structure_n_fields(extras) > 0)
			{
				g_object_set(G_OBJECT(source), "extra-headers", extras, NULL);
			}
			gst_structure_free(extras);
		}
		gst_object_unref(source);
	}
}

static bool isDirectRecordingCaps(const GstCaps *caps)
{
	if (!caps || gst_caps_is_empty(caps))
		return false;
	for (guint i = 0; i < gst_caps_get_size(caps); ++i)
	{
		const GstStructure *structure = gst_caps_get_structure(caps, i);
		const gchar *name = gst_structure_get_name(structure);
		// Only MPEG-TS is already a complete transport stream suitable for
		// direct byte-for-byte recording. Other containers must be demuxed.
		if (!strcmp(name, "video/mpegts"))
			return true;
	}
	return false;
}

void eServiceMP3Record::handlePadAdded(GstElement *element, GstPad *pad, gpointer user_data)
{
	eServiceMP3Record *_this = (eServiceMP3Record*)user_data;
	if (!_this || !pad || !_this->m_sink || !_this->m_recording_pipeline)
		return;

	if (_this->m_recording_mode == modeDirect)
		return;

	GstCaps *caps = gst_pad_get_current_caps(pad);
	if (!caps)
		caps = gst_pad_query_caps(pad, NULL);
	gchar *caps_string = caps ? gst_caps_to_string(caps) : NULL;
	eDebug("[eServiceMP3Record] new source pad caps: %s", caps_string ? caps_string : "unknown");

	if (_this->m_recording_mode == modeUnset && isDirectRecordingCaps(caps))
	{
		GstPad *sink_pad = gst_element_get_static_pad(_this->m_sink, "sink");
		if (sink_pad && gst_pad_link(pad, sink_pad) == GST_PAD_LINK_OK)
		{
			_this->m_recording_mode = modeDirect;
			eDebug("[eServiceMP3Record] recording already-multiplexed stream directly");
		}
		else
		{
			eWarning("[eServiceMP3Record] cannot link container stream to filesink");
			GST_ELEMENT_ERROR(element, STREAM, FORMAT,
				("Unsupported recording container"), ("Could not link source pad to filesink"));
		}
		if (sink_pad)
			gst_object_unref(sink_pad);
	}
	else
	{
		if (!_this->m_mux)
		{
			eWarning("[eServiceMP3Record] elementary stream requires mpegtsmux, but the muxer is unavailable");
			GST_ELEMENT_ERROR(element, STREAM, MUX,
				("Unsupported recording stream"), ("mpegtsmux is unavailable for caps %s", caps_string ? caps_string : "unknown"));
		}
		else
		{
			GstPad *mux_pad = gst_element_get_compatible_pad(_this->m_mux, pad, caps);
			if (!mux_pad)
			{
				eWarning("[eServiceMP3Record] mpegtsmux does not support source pad caps %s", caps_string ? caps_string : "unknown");
				GST_ELEMENT_ERROR(element, STREAM, MUX,
					("Unsupported recording stream"), ("mpegtsmux has no compatible sink pad for caps %s", caps_string ? caps_string : "unknown"));
			}
			else
			{
				if (_this->m_recording_mode == modeUnset &&
					!gst_element_link(_this->m_mux, _this->m_sink))
				{
					eWarning("[eServiceMP3Record] cannot link mpegtsmux to filesink");
					GST_ELEMENT_ERROR(element, STREAM, MUX,
						("Recording muxer could not be linked"), ("Cannot link mpegtsmux to filesink"));
					gst_element_release_request_pad(_this->m_mux, mux_pad);
					gst_object_unref(mux_pad);
				}
				else if (gst_pad_link(pad, mux_pad) == GST_PAD_LINK_OK)
				{
					_this->m_recording_mode = modeMux;
					eDebug("[eServiceMP3Record] linked elementary stream to MPEG-TS muxer");
					gst_object_unref(mux_pad);
				}
				else
				{
					eWarning("[eServiceMP3Record] cannot link source pad to MPEG-TS muxer");
					GST_ELEMENT_ERROR(element, STREAM, MUX,
						("Recording stream could not be linked"), ("Cannot link source pad to mpegtsmux"));
					gst_element_release_request_pad(_this->m_mux, mux_pad);
					gst_object_unref(mux_pad);
				}
			}
		}
	}

	if (caps_string)
		g_free(caps_string);
	if (caps)
		gst_caps_unref(caps);
}

gboolean eServiceMP3Record::handleAutoPlugCont(GstElement *bin, GstPad *pad, GstCaps *caps, gpointer user_data)
{
	gchar *caps_string = gst_caps_to_string(caps);
	GstCaps *target_caps = NULL;
	g_object_get(G_OBJECT(bin), "caps", &target_caps, NULL);
	gboolean continue_autoplug = gst_caps_is_any(caps) || !target_caps || !gst_caps_can_intersect(target_caps, caps);
	eDebug("[eMP3ServiceRecord] handleAutoPlugCont caps %s: %s",
		caps_string ? caps_string : "unknown",
		continue_autoplug ? "continue autoplugging" : "expose compressed/container stream");
	if (target_caps)
		gst_caps_unref(target_caps);
	g_free(caps_string);
	return continue_autoplug;
}

RESULT eServiceMP3Record::frontendInfo(ePtr<iFrontendInformation> &ptr)
{
	ptr = 0;
	return -1;
}

RESULT eServiceMP3Record::connectEvent(const sigc::slot<void(iRecordableService*,int)> &event, ePtr<eConnection> &connection)
{
	connection = new eConnection((iRecordableService*)this, m_event.connect(event));
	return 0;
}

RESULT eServiceMP3Record::stream(ePtr<iStreamableService> &ptr)
{
	ptr = 0;
	return -1;
}

RESULT eServiceMP3Record::subServices(ePtr<iSubserviceList> &ptr)
{
	ptr = 0;
	return -1;
}
