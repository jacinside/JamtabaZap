#include "FFMpegMuxer.h"
#include <QThread>

#include <algorithm>
#include <cstring>

#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QtConcurrent/QtConcurrent>
#include <QElapsedTimer>
#include <QDateTime>
#include <QMutexLocker>
#include <QMutex>

// +++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++
class BaseOutputStream
{
public:
    BaseOutputStream()
        : stream(nullptr),
          frame(nullptr),
          tempFrame(nullptr)
    {

    }

    virtual ~BaseOutputStream()
    {
        avcodec_free_context(&stream->codec);
        //av_frame_free(&frame);
        //av_frame_free(&tempFrame);
    }

    AVStream *stream;
    AVFrame *frame;
    AVFrame *tempFrame;     // used to rescale/resample
};

class FFMpegMuxer::VideoOutputStream : public BaseOutputStream
{
public:
    VideoOutputStream()
        : swsContext(nullptr)
    {

    }

    ~VideoOutputStream()
    {
        if (swsContext)
            sws_freeContext(swsContext);

    }

    SwsContext *swsContext; // used to rescale images
};

class FFMpegMuxer::AudioOutputStream : public BaseOutputStream
{
public:
    AudioOutputStream()
        : swrContext(nullptr),
          samplesCount(0)
    {

    }

    ~AudioOutputStream()
    {
        qDebug() << "closing audio outputstream";
        if (swrContext)
            swr_free(&swrContext);
    }

    SwrContext *swrContext; // resampler
    int samplesCount;
};

// +++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++

FFMpegMuxer::FFMpegMuxer(QObject *parent) :
      QObject(parent),
      encodeVideo(false),
      encodeAudio(false),
      videoPts(0),
      encodedFrames(0),
      audioStream(nullptr),
      codec(nullptr),
      codecContext(nullptr),
      frame(nullptr),
      tempFrame(nullptr),
      swsContext(nullptr),
      videoResolution(QSize(320, 240)),
      videoFrameRate(25),
      videoBitRate(static_cast<uint>(FFMpegMuxer::VideoQualityMedium)),
      initialized(false),
      startNewIntervalRequested(false),
      continuousMode(false),
      keyFrameRequested(false),
      pendingFrames(0),
      skippedFrames(0),
      rgbToYuvContext(nullptr)
{
    av_register_all();

    av_log_set_level(AV_LOG_QUIET); // disabling ffmpeg encoder messages

    threadPool.setMaxThreadCount(1);
}

void FFMpegMuxer::initialize()
{
    //QMutexLocker locker(&mutex);

    encodeAudio = encodeVideo = false;
    audioStream = nullptr;

    videoPts = 0;
    encodedFrames = 0;
}

FFMpegMuxer::~FFMpegMuxer()
{
    finish();
    threadPool.waitForDone();
    if (rgbToYuvContext)
        sws_freeContext(rgbToYuvContext);
}

void FFMpegMuxer::finish()
{
    QtConcurrent::run(&threadPool, this, &FFMpegMuxer::finishCurrentInterval);

}

void FFMpegMuxer::encodeImage(const QImage &image, bool async)
{
    // encoding in a separated thread

    // The encoder may not keep up: frames are skipped rather than piling up, which would use more
    // memory and send them later and later.
    {
        QMutexLocker locker(&timingMutex);
        const auto now = QDateTime::currentMSecsSinceEpoch();
        if (timing.lastSubmitMs > 0)
            timing.gapMaxMs = qMax(timing.gapMaxMs, now - timing.lastSubmitMs);
        timing.lastSubmitMs = now;
        timing.submitted++;
        timing.imageFormat = image.format();
    }

    if (async && pendingFrames >= MAX_PENDING_FRAMES) {
        skippedFrames++;
        return;
    }
    pendingFrames++;

    auto lambda = [=](){
        struct Done { std::atomic_int &count; ~Done() { count--; } } done { pendingFrames };

        static const int testDelay = qEnvironmentVariableIntValue("JT_TEST_ENCODE_DELAY_MS");
        if (testDelay > 0)
            QThread::msleep(testDelay);


        if (startNewIntervalRequested) {
            if (prepareToEncodeNewInterval())
                startNewIntervalRequested = false;
        }

        if (encodeVideo && !image.isNull()) {
            // the frame was picked before a size change that has already reached the encoder
            const auto sized = image.size() == videoResolution ? image : image.scaled(videoResolution);
            if (sized.size() != image.size()) {
                QMutexLocker locker(&timingMutex);
                timing.rescaled++;
            }
            encodeVideo = !doEncodeVideoFrame(sized);
        }
        return 0;
    };

    if (async)
        QtConcurrent::run(&threadPool, lambda);
    else
        lambda();
}

void FFMpegMuxer::encodeAudioFrame()
{
    //QMutexLocker locker(&mutex);
    //if (!initialized)
    //    return;

    //if (encodeAudio)
    //    encodeAudio = !doEncodeAudioFrame();
}

void FFMpegMuxer::addCaptureTime(qint64 microseconds)
{
    QMutexLocker locker(&timingMutex);
    timing.captureUs += microseconds;
    timing.captureMaxUs = qMax(timing.captureMaxUs, microseconds);
}

QString FFMpegMuxer::takeTimingReport()
{
    QMutexLocker locker(&timingMutex);
    const auto t = timing;
    timing = Timing();
    timing.lastSubmitMs = t.lastSubmitMs;
    const auto avg = [](qint64 total, int count) { return count > 0 ? total / count / 1000.0 : 0.0; };
    return QStringLiteral("Video timing: %1x%2 at %3 fps, %4 x264 threads | camera frames %5 (largest gap %6 ms, image format %7, rescaled %8) | "
                          "pick+scale+preview on the main thread avg %9 ms max %10 ms | encoded %11: convert avg %12 ms max %13 ms, x264 avg %14 ms max %15 ms")
        .arg(videoResolution.width()).arg(videoResolution.height()).arg(videoFrameRate)
        .arg(codecContext ? codecContext->thread_count : -1)
        .arg(t.submitted).arg(t.gapMaxMs).arg(t.imageFormat).arg(t.rescaled)
        .arg(avg(t.captureUs, t.submitted), 0, 'f', 1).arg(t.captureMaxUs / 1000.0, 0, 'f', 1)
        .arg(t.encoded)
        .arg(avg(t.convertUs, t.encoded), 0, 'f', 1).arg(t.convertMaxUs / 1000.0, 0, 'f', 1)
        .arg(avg(t.encodeUs, t.encoded), 0, 'f', 1).arg(t.encodeMaxUs / 1000.0, 0, 'f', 1);
}

void FFMpegMuxer::startNewInterval()
{
    if (continuousMode && initialized)
        return; // the interval boundary only asks for a key frame in this mode

    startNewIntervalRequested = true;
}

void FFMpegMuxer::setContinuousMode(bool continuous)
{
    continuousMode = continuous;
}

void FFMpegMuxer::restart()
{
    startNewIntervalRequested = true;
}

void FFMpegMuxer::requestKeyFrame()
{
    keyFrameRequested = true;
}

bool FFMpegMuxer::prepareToEncodeNewInterval()
{
    if(initialized)
        finishCurrentInterval();

    initialized = false;

    initialize();

    // Add the audio and video streams using the default format codecs and initialize the codecs.

    AVDictionary * opts = nullptr;
    AVCodecID codecID = AV_CODEC_ID_H264;
    encodeVideo = addVideoStream(codecID, &opts);

    encodeAudio = false;

    // Now that all the parameters are set, we can open the audio and video codecs and allocate the necessary encode buffers.
    if (encodeVideo)
        if(!openVideoCodec(codec, &opts))
            return false;

    initialized = true;

    return initialized;
}

bool FFMpegMuxer::finishCurrentInterval()
{
    if (!initialized)
        return false;

    if (!codecContext || (codecContext && !avcodec_is_open(codecContext))) {
        return false;
    }

    if (audioStream) {
        if (!audioStream->stream->codec || !avcodec_is_open(audioStream->stream->codec)) {
            qCritical() << "audio codec is null or not opened!";
            return false;
        }
    }

    // drain non encoded frames in last interval
    bool finished = false;
    do {
        finished = doEncodeVideoFrame(QImage());
    }
    while(!finished);

    audioStream.reset(nullptr);

    initialized = false;
    encodedFrames = 0;

    if (frame) {
        av_frame_free(&frame);
        frame = nullptr;
    }

    if (tempFrame) {
        av_frame_free(&tempFrame);
        tempFrame = nullptr;
    }

    if (codecContext) {
        avcodec_free_context(&codecContext);
        codecContext = nullptr;
    }

    if (codec) {
        codec = nullptr;
    }

    emit encodingFinished();
    return true;
}

bool FFMpegMuxer::addVideoStream(AVCodecID codecID, AVDictionary **opts)
{
    // find the encoder, preferring x264: its options below don't apply to the others
    codec = avcodec_find_encoder_by_name("libx264");
    if (!codec)
        codec = avcodec_find_encoder(codecID);
    if (!codec) {
        qCritical() << "Could not find encoder for " << avcodec_get_name(codecID);
        return false;
    }

    codecContext = avcodec_alloc_context3(codec);
    if (!codecContext) {
        qCritical() << "Could not alloc an encoding context";
        return false;
    }

    codecContext->codec_id = codecID;
    codecContext->bit_rate = videoBitRate;
    codecContext->rc_max_rate = videoBitRate;
    codecContext->rc_buffer_size = videoBitRate;
    codecContext->width    = videoResolution.width(); // Resolution must be a multiple of two.
    codecContext->height   = videoResolution.height();

    /** timebase: This is the fundamental unit of time (in seconds) in terms
         * of which frame timestamps are represented. For fixed-fps content,
         * timebase should be 1/framerate and timestamp increments should be
         * identical to 1. */
    codecContext->time_base = AVRational{ 1, static_cast<int>(videoFrameRate) };

    // As many threads as the machine has: FFmpeg's default is one, and a single core can't encode
    // HD at its frame rate on many machines. With tune=zerolatency x264 splits each frame in slices
    // among them, which adds no delay.
    codecContext->thread_count = 0;

    // Continuous mode: an IDR on request at each interval start, and one every 2 s besides. With one
    // per interval the stream had nowhere to cut but the interval start: the bot's HLS segments
    // (live page, OBS) lasted a whole interval and the tile froze while the next one was written.
    codecContext->gop_size = continuousMode ? std::max(1, static_cast<int>(videoFrameRate) * 2) : 30;
    codecContext->pix_fmt = AV_PIX_FMT_YUV420P;

    if (codecContext->codec_id == AV_CODEC_ID_H264) {
        // HD costs about nine times as many pixels as SD per frame, and more frames
        const bool big = videoResolution.width() > 640;
        int ret = av_dict_set(opts, "preset", big ? "superfast" : "veryfast", 0);
        if (ret != 0) {
            qCritical() << "Error setting h264 preset" << av_error_to_qt_string(ret) << ret;
            return false;
        }

        if (continuousMode) {
            av_dict_set(opts, "tune", "zerolatency", 0);
            av_dict_set(opts, "profile", "baseline", 0);
            av_dict_set(opts, "forced-idr", "1", 0);
            av_dict_set(opts, "x264-params", "scenecut=0", 0); // key frames only where asked and every gop_size
        }
    }

    return true;
}


AVFrame * FFMpegMuxer::allocAudioFrame(enum AVSampleFormat sampleFormat, uint64_t channelLayout, int sampleRate, int nbSamples)
{
    AVFrame *frame = av_frame_alloc();
    if (!frame) {
        qCritical() << "Error allocating an audio frame";
        return nullptr;
    }

    frame->format = sampleFormat;
    frame->channel_layout = channelLayout;
    frame->sample_rate = sampleRate;
    frame->nb_samples = nbSamples;

    if (nbSamples) {
        int ret = av_frame_get_buffer(frame, 0);
        if (ret < 0) {
            qCritical() << "Error allocating an audio buffer";
            return nullptr;
        }
    }

    return frame;
}

void FFMpegMuxer::openAudioCodec(AVCodec *codec)
{
    Q_UNUSED(codec);
    AVCodecContext *codecContext = audioStream->stream->codec;

    /* open it */
//    av_dict_copy(&opt, options, 0);
//    int ret = avcodec_open2(codecContext, codec, &opt);
//    av_dict_free(&opt);
//    if (ret < 0) {
//        qCritical() << "Could not open audio codec: " << av_err2str(ret);
//        exit(1);
//    }

//    /* init signal generator */
//    ost->t     = 0;
//    ost->tincr = 2 * M_PI * 110.0 / c->sample_rate;
//    /* increment frequency by 110 Hz per second */
//    ost->tincr2 = 2 * M_PI * 110.0 / c->sample_rate / c->sample_rate;

    int nbSamples;
    if (codecContext->codec->capabilities & AV_CODEC_CAP_VARIABLE_FRAME_SIZE)
        nbSamples = 10000;
    else
        nbSamples = codecContext->frame_size;

    audioStream->frame     = allocAudioFrame(codecContext->sample_fmt, codecContext->channel_layout,
                                       codecContext->sample_rate, nbSamples);
    audioStream->tempFrame = allocAudioFrame(AV_SAMPLE_FMT_S16, codecContext->channel_layout,
                                       codecContext->sample_rate, nbSamples);

    /* copy the stream parameters to the muxer */
    int ret = avcodec_parameters_from_context(audioStream->stream->codecpar, codecContext);
    if (ret < 0) {
        qCritical() << "Could not copy the stream parameters";
        return;
    }

    audioStream->swrContext = swr_alloc();     /* create resampler context */
    if (!audioStream->swrContext) {
        qCritical() << "Could not allocate resampler context";
        return;
    }

    /* set options */
    av_opt_set_int       (audioStream->swrContext, "in_channel_count",   codecContext->channels,       0);
    av_opt_set_int       (audioStream->swrContext, "in_sample_rate",     codecContext->sample_rate,    0);
    av_opt_set_sample_fmt(audioStream->swrContext, "in_sample_fmt",      AV_SAMPLE_FMT_S16, 0);
    av_opt_set_int       (audioStream->swrContext, "out_channel_count",  codecContext->channels,       0);
    av_opt_set_int       (audioStream->swrContext, "out_sample_rate",    codecContext->sample_rate,    0);
    av_opt_set_sample_fmt(audioStream->swrContext, "out_sample_fmt",     codecContext->sample_fmt,     0);

    if ((ret = swr_init(audioStream->swrContext)) < 0) {     /* initialize the resampling context */
        qCritical() << "Failed to initialize the resampling context";
    }
}

/**
 * encode one audio frame and send it to the muxer
 * return true when encoding is finished, false otherwise
 */
bool FFMpegMuxer::doEncodeAudioFrame()
{
    AVPacket packet = AVPacket(); // avoiding initializing with {0} because GCC is emiting a warning -> data and size must be 0;
    AVFrame *frame;

    av_init_packet(&packet);
    AVCodecContext *codecContext = audioStream->stream->codec;

    frame = nullptr; // TODO convert SamplesBuffer to frame

    if (frame) {
        /* convert samples from native format to destination codec format, using the resampler */
        /* compute destination number of samples */
        int dst_nb_samples = av_rescale_rnd(swr_get_delay(audioStream->swrContext, codecContext->sample_rate) + frame->nb_samples,
                                        codecContext->sample_rate, codecContext->sample_rate, AV_ROUND_UP);
        av_assert0(dst_nb_samples == frame->nb_samples);

        /* when we pass a frame to the encoder, it may keep a reference to it
         * internally;
         * make sure we do not overwrite it here
         */
        int ret = av_frame_make_writable(audioStream->frame);
        if (ret < 0)
            exit(1);

        /* convert to destination format */
        ret = swr_convert(audioStream->swrContext, audioStream->frame->data, dst_nb_samples, (const uint8_t **)frame->data, frame->nb_samples);
        if (ret < 0) {
            qCritical() << "Error while converting";
            exit(1);
        }
        frame = audioStream->frame;

        frame->pts = av_rescale_q(audioStream->samplesCount, AVRational{1, codecContext->sample_rate}, codecContext->time_base);
        audioStream->samplesCount += dst_nb_samples;
    }

    int gotPacket;
    int ret = avcodec_encode_audio2(codecContext, &packet, frame, &gotPacket);
    if (ret < 0) {
        qCritical() << "Error encoding audio frame: " << av_error_to_qt_string(ret);
        exit(1);
    }

    if (gotPacket) {
//        ret = writeFrame(&codecContext->time_base, &packet);
//        if (ret < 0) {
//            qCritical() << "Error while writing audio frame: " << av_error_to_qt_string(ret);
//            exit(1);
//        }
    }

    return (frame || gotPacket) ? false : true;
}

/**************************************************************/
/* video output */

AVFrame *FFMpegMuxer::allocPicture(enum AVPixelFormat pixelFormat, int width, int height)
{
    auto picture = av_frame_alloc();
    if (!picture)
        return nullptr;

    picture->format = pixelFormat;
    picture->width  = width;
    picture->height = height;

    /* allocate the buffers for the frame data */
    int ret = av_frame_get_buffer(picture, 32);
    if (ret < 0) {
        qCritical() << "Could not allocate frame data.";
        return nullptr;
    }

    return picture;
}

bool FFMpegMuxer::openVideoCodec(AVCodec *codec, AVDictionary **opts)
{
    if (!opts) {
        qWarning() << "Error FFMpegMuxer::openVideoCodec, opts is null";
        return false;
    }

    qInfo() << "Video encoder:" << codec->name << "size" << codecContext->width << "x" << codecContext->height;

    int ret = avcodec_open2(codecContext, codec, opts); /* open the codec */
    if (ret < 0) {
        qCritical() << "Could not open video codec: " << av_error_to_qt_string(ret) << ret;
        return false;
    }

    /* allocate and init a re-usable frame */
    frame = allocPicture(codecContext->pix_fmt, codecContext->width, codecContext->height);

    if (!frame) {
        qCritical() << "Could not allocate video frame";
        return false;
    }

    /* If the output format is not YUV420P, then a temporary YUV420P picture is needed too. It is then converted to the required output format. */
    tempFrame = nullptr;
    if (codecContext->pix_fmt != AV_PIX_FMT_YUV420P) {
        tempFrame = allocPicture(AV_PIX_FMT_YUV420P, codecContext->width, codecContext->height);
        if (!tempFrame) {
            qCritical() << "Could not allocate temporary picture";
            return false;
        }
    }

    return true;
}

void FFMpegMuxer::imageToYuvPicture(const QImage &image, AVFrame *picture, int width, int height)
{
    if (!picture)
        return;

    //avoiding crash when camera preview is resized
    width = qMin(width, image.width());
    height = qMin(height, image.height());

    const auto rgb = image.format() == QImage::Format_RGB32 ? image : image.convertToFormat(QImage::Format_RGB32);

    rgbToYuvContext = sws_getCachedContext(rgbToYuvContext, width, height, AV_PIX_FMT_BGRA, width, height, AV_PIX_FMT_YUV420P,
                                           SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!rgbToYuvContext)
        return;

    const uint8_t *source[4] = { rgb.constBits(), nullptr, nullptr, nullptr };
    const int stride[4] = { static_cast<int>(rgb.bytesPerLine()), 0, 0, 0 };
    picture->quality = 0;
    sws_scale(rgbToYuvContext, source, stride, 0, height, picture->data, picture->linesize);
}

void FFMpegMuxer::RGBtoYUV420P(const uint8_t *bufferRGB, uint8_t *bufferYUV, uint rgbIncrement, bool swapRGB, int width, int height)
{
    if (!bufferRGB || !bufferYUV)
        return;

    const unsigned iPlaneSize = width * height;
    const unsigned iHalfWidth = width >> 1;

    // get pointers to the data
    uint8_t *yplane  = bufferYUV;
    uint8_t *uplane  = bufferYUV + iPlaneSize;
    uint8_t *vplane  = bufferYUV + iPlaneSize + (iPlaneSize >> 2);
    const uint8_t *bufferRGBIndex = bufferRGB;

    int iRGBIdx[3];
    iRGBIdx[0] = 0;
    iRGBIdx[1] = 1;
    iRGBIdx[2] = 2;
    if (swapRGB)  {
        iRGBIdx[0] = 2;
        iRGBIdx[2] = 0;
    }

    for (int y = 0; y < (int) height; y++) {
         uint8_t *yline  = yplane + (y * width);
         uint8_t *uline  = uplane + ((y >> 1) * iHalfWidth);
         uint8_t *vline  = vplane + ((y >> 1) * iHalfWidth);

         for (int x=0; x<width; x+=2) {
              RGBtoYUV(bufferRGBIndex[iRGBIdx[0]], bufferRGBIndex[iRGBIdx[1]], bufferRGBIndex[iRGBIdx[2]], *yline, *uline, *vline);
              bufferRGBIndex += rgbIncrement;
              yline++;
              RGBtoYUV(bufferRGBIndex[iRGBIdx[0]], bufferRGBIndex[iRGBIdx[1]], bufferRGBIndex[iRGBIdx[2]], *yline, *uline, *vline);
              bufferRGBIndex += rgbIncrement;
              yline++;
              uline++;
              vline++;
         }
    }
}

void FFMpegMuxer::fillFrameWithImageData(const QImage &image)
{
    /* when we pass a frame to the encoder, it may keep a reference to it internally; make sure we do not overwrite it here */
    if (av_frame_make_writable(frame) < 0) {
        qCritical() << "frame not writable";
        return;
    }

    if (!codecContext) {
        qCritical() << "Error in FFMpegMuxer::fillFrameWithImageData, codecContext is null";
        return;
    }

    if (codecContext->pix_fmt != AV_PIX_FMT_YUV420P) { /* need image convertion? as we only generate a YUV420P picture, we must convert it to the codec pixel format if needed */
        if (!swsContext) {
            swsContext = sws_getContext(image.width(), image.height(), AV_PIX_FMT_YUV420P, codecContext->width, codecContext->height, codecContext->pix_fmt, SWS_BICUBIC, NULL, NULL, NULL);
            if (!swsContext) {
                qCritical() << "Could not initialize the conversion context";
                return;
            }
        }

        if (!tempFrame) {
            qCritical() << "Error in FFMpegMuxer::fillFrameWithImageData, tempFrame is null";
            return;
        }

        imageToYuvPicture(image, tempFrame, codecContext->width, codecContext->height);
        sws_scale(swsContext, (const uint8_t * const *)tempFrame->data, tempFrame->linesize, 0, codecContext->height, frame->data, frame->linesize);
    }
    else {
        if (!frame) {
            qCritical() << "Error in FFMpegMuxer::fillFrameWithImageData, frame is null";
            return;
        }
        imageToYuvPicture(image, frame, codecContext->width, codecContext->height);
    }

    frame->pts = videoPts++;
}

/*
 * encode one video frame and send it to the muxer
 * return true when encoding is finished, false otherwise
 */
bool FFMpegMuxer::doEncodeVideoFrame(const QImage &image)
{
    if (!initialized)
        return false;

    if (!codec || !codecContext)
        return false;

    if (!frame)
        return false;

    if(avcodec_is_open(codecContext) <= 0) {
        qCritical() << "Codec is not opened!";
        return false;
    }

    QElapsedTimer stage;
    stage.start();
    if (!image.isNull())
        fillFrameWithImageData(image);
    const qint64 convertUs = stage.nsecsElapsed() / 1000;
    stage.restart();

    frame->pict_type = (!image.isNull() && keyFrameRequested.exchange(false)) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

    // send the image to encoder, send nullpr if finishing
    int ret = avcodec_send_frame(codecContext, (!image.isNull()) ? frame : nullptr);

    if (!image.isNull()) {
        if (ret != 0 && ret != AVERROR_EOF) {
            qCritical() << "Error encoding video frame: " << av_error_to_qt_string(ret) << ret;
            return false;
        }
    }

    // get the encoded packet
    AVPacket packet = AVPacket();// avoiding {0} initializer because GCC is emitting warning;
    packet.size = 0;
    packet.data = nullptr;
    packet.stream_index = 0; // always using the first stream

    av_init_packet(&packet);

    ret = avcodec_receive_packet(codecContext, &packet);

    if (!image.isNull()) {
        const qint64 encodeUs = stage.nsecsElapsed() / 1000;
        QMutexLocker locker(&timingMutex);
        timing.encoded++;
        timing.convertUs += convertUs;
        timing.convertMaxUs = qMax(timing.convertMaxUs, convertUs);
        timing.encodeUs += encodeUs;
        timing.encodeMaxUs = qMax(timing.encodeMaxUs, encodeUs);
    }

    if (ret == 0 || ret == AVERROR(EAGAIN)) {
        if (ret == 0) { // we have a decoded frame?
            QByteArray encodedBytes(reinterpret_cast<const char*>(packet.data), packet.size);
            bool isFirstPacket = continuousMode ? (packet.flags & AV_PKT_FLAG_KEY) != 0 : encodedFrames == 0;
            emit dataEncoded(encodedBytes, isFirstPacket);
            encodedFrames++;
            av_packet_unref(&packet);
        }
        av_free_packet(&packet);

        return false;
    }

    av_free_packet(&packet);

    if (ret != AVERROR_EOF)
        qCritical() << "Error receiving encoded video:" << av_error_to_qt_string(ret) << ret << "encoder" << codec->name;

    // A failed packet doesn't end a session: the encoder stays open until the app closes it.
    return continuousMode && !image.isNull() ? false : true;
}
