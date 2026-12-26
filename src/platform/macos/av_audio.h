/**
 * @file src/platform/macos/av_audio.h
 * @brief Declarations for macOS Core Audio Process Tap system audio capture (Apple Silicon / macOS 15+).
 */
#pragma once

// platform includes
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>

// standard includes
#include <cstdint>

// lib includes
#include <TPCircularBuffer.h>

NS_ASSUME_NONNULL_BEGIN

// Forward declarations
@class AVAudio;
@class CATapDescription;

namespace platf {
  /**
   * @brief Provide captured PCM frames to AudioConverter.
   */
  OSStatus audioConverterComplexInputProc(
    AudioConverterRef _Nullable inAudioConverter,
    UInt32 *_Nonnull ioNumberDataPackets,
    AudioBufferList *_Nonnull ioData,
    AudioStreamPacketDescription *_Nullable *_Nullable outDataPacketDescription,
    void *_Nonnull inUserData
  );

  /**
   * @brief Receive system-audio tap samples from Core Audio.
   */
  OSStatus systemAudioIOProc(
    AudioObjectID inDevice,
    const AudioTimeStamp *_Nullable inNow,
    const AudioBufferList *_Nullable inInputData,
    const AudioTimeStamp *_Nullable inInputTime,
    AudioBufferList *_Nullable outOutputData,
    const AudioTimeStamp *_Nullable inOutputTime,
    void *_Nullable inClientData
  );

  /**
   * @brief Frames of audio the shared ring buffer holds: 200 ms at 48 kHz.
   */
  constexpr UInt32 audio_ring_frames = 9600;
}  // namespace platf

struct AudioConverterInputData {
  float *inputData;
  UInt32 inputFrames;
  UInt32 framesProvided;
  UInt32 deviceChannels;
  AVAudio *avAudio;
};

typedef struct {
  AVAudio *avAudio;
  UInt32 clientRequestedChannels;
  UInt32 clientRequestedSampleRate;
  UInt32 clientRequestedFrameSize;
  UInt32 aggregateDeviceSampleRate;
  UInt32 aggregateDeviceChannels;
  AudioConverterRef _Nullable audioConverter;
  float *_Nullable conversionBuffer;
  UInt32 conversionBufferSize;
} AVAudioIOProcData;

/**
 * @brief Core Audio Process Tap capture class for macOS system-wide audio capture.
 */
@interface AVAudio: NSObject {
@public
  TPCircularBuffer audioSampleBuffer;
  dispatch_semaphore_t audioSemaphore;
  uint64_t droppedBytes;
@private
  AudioObjectID tapObjectID;
  AudioObjectID aggregateDeviceID;
  AudioDeviceIOProcID ioProcID;
  AVAudioIOProcData *_Nullable ioProcData;
}

@property (nonatomic, assign) BOOL hostAudioEnabled;

- (int)setupSystemTap:(UInt32)sampleRate frameSize:(UInt32)frameSize channels:(UInt8)channels;
- (void)initializeAudioBuffer:(UInt8)channels;
- (void)cleanupAudioBuffer;
- (uint64_t)takeDroppedBytes;
- (void)cleanupSystemTapContext:(nullable id)tapDescription;
- (int)initializeSystemTapContext:(UInt32)sampleRate frameSize:(UInt32)frameSize channels:(UInt8)channels;
- (nullable CATapDescription *)createSystemTapDescriptionForChannels:(UInt8)channels;
- (OSStatus)createAggregateDeviceWithTapDescription:(CATapDescription *)tapDescription sampleRate:(UInt32)sampleRate frameSize:(UInt32)frameSize;

@end

NS_ASSUME_NONNULL_END
