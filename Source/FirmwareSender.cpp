/*
  g++ -std=c++11 -ISource -IJuceLibraryCode Source/FirmwareSender.cpp Source/sysex.c JuceLibraryCode/modules/juce_core/juce_core.cpp JuceLibraryCode/modules/juce_audio_basics/juce_audio_basics.cpp JuceLibraryCode/modules/juce_audio_devices/juce_audio_devices.cpp JuceLibraryCode/modules/juce_events/juce_events.cpp -lpthread -ldl -lX11 -lasound
*/
#ifndef _WIN32
#include <unistd.h>
#endif
#include <stdint.h>
#include <math.h>
#include "JuceHeader.h"
#include "OpenWareMidiControl.h"
#include "crc32.h"
#include "sysex.h"
#include "MidiStatus.h"

#define MESSAGE_SIZE 8
#define DEFAULT_BLOCK_SIZE (248-MESSAGE_SIZE)
#define DEFAULT_BLOCK_DELAY 20 // wait in milliseconds between sysex messages

static bool quiet = false;

class CommandLineException : public std::exception {
private:
  juce::String cause;
public:
  CommandLineException(juce::String c) : cause(c) {}
  juce::String getCause() const {
    return cause;
  }
  const char* what() const noexcept {
    return getCause().toUTF8();
  }
};

class FirmwareSender {
private:
  bool running = false;
  bool verbose = false;
  std::unique_ptr<MidiOutput> midiout;
  std::unique_ptr<File> fileout;
  std::unique_ptr<File> input;
  std::unique_ptr<OutputStream> out;
  int blockDelay = DEFAULT_BLOCK_DELAY;
  int blockSize = DEFAULT_BLOCK_SIZE;
  int storeSlot = -1;
  int eraseSlot = -1;
  juce::String saveName;
  bool doRun = false;
  bool doFlash = false;
  uint32_t flashChecksum;
  uint8_t deviceNum = MIDI_SYSEX_OMNI_DEVICE;
  uint32_t partSize = 0;
  uint32_t slotSize = 128*1024;
public:
  void listDevices(const Array<MidiDeviceInfo>& devices){
    for(int i=0; i<devices.size(); ++i)
      std::cout << i << ": " << devices[i].name << std::endl;
  }

  std::unique_ptr<MidiOutput> openMidiOutput(const String& name){
    std::unique_ptr<MidiOutput> output = NULL;
    Array<MidiDeviceInfo> outputs = MidiOutput::getAvailableDevices();
    for(int i=0; i<outputs.size(); ++i){
      if(outputs[i].name.trim().matchesWildcard(name, true)){
	if(verbose)
	  std::cout << "opening MIDI output " << outputs[i].name << std::endl;
	output = MidiOutput::openDevice(outputs[i].identifier);
	break;
      }
    }
    if(output != NULL)
      output->startBackgroundThread();
    return output;
  }

  void send(MemoryBlock& block){
    send((unsigned char*)block.getData(), block.getSize());
  }

  void send(unsigned char* data, size_t size){
    if(verbose)
      std::cout << "sending " << std::dec << size << " bytes" << std::endl;
    if(out != NULL){
      out->writeByte(SYSEX);
      out->write(data, size);
      out->writeByte(SYSEX_EOX);
      out->flush();
    }
    if(midiout != NULL)
      midiout->sendMessageNow(juce::MidiMessage::createSysExMessage(data, (int)size));
  }

  void usage(){
    std::cerr << getApplicationName() << std::endl 
	      << "usage:" << std::endl
	      << "-h or --help\tprint this usage information and exit" << std::endl
	      << "-l or --list\tlist available MIDI ports and exit" << std::endl
	      << "-in FILE\tinput FILE" << std::endl
	      << "-out DEVICE\tsend output to MIDI interface DEVICE" << std::endl
	      << "-id NUM\t\tsend to OWL device NUM" << std::endl
	      << "-split NUM\tsplit into parts of no more than NUM kilobytes of data" << std::endl
	      << "-save FILE\twrite output to FILE" << std::endl
	      << "-store NUM\tstore in slot NUM" << std::endl
	      << "-name NAME\tsave resource as NAME" << std::endl
	      << "-run\t\tstart patch after upload" << std::endl
	      << "-flash NUM\tflash firmware with checksum NUM" << std::endl
	      << "-erase NUM\terase the patch or resource stored in slot NUM" << std::endl
	      << "-d NUM\t\tdelay for NUM milliseconds between blocks" << std::endl
	      << "-s NUM\t\tlimit SysEx messages to NUM bytes" << std::endl
	      << "-q or --quiet\treduce status output" << std::endl
	      << "-v or --verbose\tincrease status output" << std::endl
      ;
  }

  void configure(int argc, char* argv[]) {
    for(int i=1; i<argc; ++i){
      juce::String arg = juce::String(argv[i]);
      if(arg.compare("-h") == 0 || arg.compare("--help") == 0 ){
	usage();
	throw CommandLineException(juce::String());
      }else if(arg.compare("-q") == 0 || arg.compare("--quiet") == 0 ){
	quiet = true;
      }else if(arg.compare("-v") == 0 || arg.compare("--verbose") == 0 ){
	verbose = true;
      }else if(arg.compare("-l") == 0 || arg.compare("--list") == 0){
	std::cout << "MIDI input devices:" << std::endl;
	listDevices(MidiInput::getAvailableDevices());
	std::cout << "MIDI output devices:" << std::endl;
	listDevices(MidiOutput::getAvailableDevices());
	throw CommandLineException(juce::String());
      }else if(arg.compare("-d") == 0 && ++i < argc){
	blockDelay = juce::String(argv[i]).getIntValue();
      }else if(arg.compare("-s") == 0 && ++i < argc){
	blockSize = juce::String(argv[i]).getIntValue() - MESSAGE_SIZE;
      }else if(arg.compare("-store") == 0 && ++i < argc){
	storeSlot = juce::String(argv[i]).getIntValue();
      }else if(arg.compare("-name") == 0 && ++i < argc){
	saveName = juce::String(argv[i]);
      }else if(arg.compare("-run") == 0){
	doRun = true;
      }else if(arg.compare("-flash") ==0 && ++i < argc){
	doFlash = true;
	flashChecksum = juce::String(argv[i]).getHexValue32();
	std::cout << "Sending FLASH command with checksum " << std::hex << flashChecksum << std::endl;	
      }else if(arg.compare("-erase") == 0 && ++i < argc){
	// The device takes the slot as a byte: 0xff (and so 255, 511, ...) erases all of its storage, and 0 is no
	// slot. Only 1 to 254 are sent.
	juce::String num = juce::String(argv[i]).trim();
	if(num.isEmpty() || !num.containsOnly("0123456789") || num.length() > 3 ||
	   num.getIntValue() < 1 || num.getIntValue() > 254)
	  throw CommandLineException("Invalid slot for -erase: "+num+" (1 to 254)");
	eraseSlot = num.getIntValue();
      }else if(arg.compare("-in") == 0 && ++i < argc){
	juce::String name = juce::String(argv[i]);
	input = std::make_unique<File>(File::getCurrentWorkingDirectory().getChildFile(name));
	if(!input->exists())
	  throw CommandLineException("No such file: "+name);
      }else if(arg.compare("-out") == 0 && ++i < argc){
	juce::String name = juce::String(argv[i]);
	midiout = openMidiOutput(name);
	if(midiout == NULL)
	  throw CommandLineException("MIDI device not available: "+name);  
      }else if(arg.compare("-save") == 0 && ++i < argc){
	juce::String name = juce::String(argv[i]);
	fileout = std::make_unique<File>(File::getCurrentWorkingDirectory().getChildFile(name));
	// fileout = new juce::File(name);
      }else if(arg.compare("-id") == 0 && ++i < argc){
	deviceNum = juce::String(argv[i]).getIntValue();
      }else if(arg.compare("-split") == 0 && ++i < argc){
	partSize = juce::String(argv[i]).getIntValue() * 1024;
      }else{
	usage();
	throw CommandLineException(juce::String());
      }
    }
    if(eraseSlot > 0){
      if(input != NULL || storeSlot >= 0 || saveName.isNotEmpty() || doRun || doFlash || partSize)
	throw CommandLineException("-erase cannot be combined with -in, -store, -name, -run, -flash or -split");
      if(midiout == NULL && fileout == NULL){
	usage();
	throw CommandLineException(juce::String());
      }
    }else if(input == NULL || (midiout == NULL && fileout == NULL)){
      usage();
      throw CommandLineException(juce::String());
    }
    if(midiout == NULL && blockDelay == DEFAULT_BLOCK_DELAY)
      blockDelay = 0;
  }

  void run(){
    running = true;
    if(eraseSlot > 0){
      sendErase();
      stop();
      return;
    }
    if(!quiet){
      std::cout << "Sending file " << input->getFileName() << std::endl; 
      if(midiout != NULL)
	std::cout << "\tto MIDI output" << std::endl; 
      if(fileout != NULL)
	std::cout << "\tto SysEx file " << fileout->getFullPathName() << std::endl;       
    }
    std::unique_ptr<InputStream> in = input->createInputStream();
    size_t size = input->getSize(); // amount of data, excluding checksum
    while(partSize && size > partSize){
      sendPart(in.get(), partSize);
      size -= partSize;
      if(fileout != NULL){
	fileout = std::make_unique<File>(fileout->getNonexistentSibling());
	std::cout << "\tto SysEx file " << fileout->getFullPathName() << std::endl;
      }
      if(storeSlot >= 0)
	storeSlot += partSize/slotSize;
    }
    sendPart(in.get(), size);
    stop();
  }

  void sendPart(InputStream* in, size_t size){
    if(verbose)
      std::cout << "sending " << std::dec << size << " bytes" << std::endl;
		
    const uint8_t header[] =  { MIDI_SYSEX_MANUFACTURER, deviceNum, SYSEX_FIRMWARE_UPLOAD };
    int binblock = (int)floor(blockSize*7/8);

    if(fileout != NULL){
      fileout->deleteFile();
      fileout->create();
      out = fileout->createOutputStream();
    }
    int packageIndex = 0;
    MemoryBlock block;
    block.append(header, sizeof(header));
    encodeInt(block, packageIndex++);
    unsigned char* buffer = (unsigned char*)alloca(binblock*sizeof(unsigned char));
    unsigned char* sysex = (unsigned char*)alloca(blockSize*sizeof(unsigned char));
    encodeInt(block, (uint32_t)size);
    // send first message with index and length
    send(block);

    uint32_t checksum = 0;
    for(int i=0; i < size && running;){
      binblock = std::min(binblock, (int)(size-i));
      block = MemoryBlock();
      block.append(header, sizeof(header));
      encodeInt(block, packageIndex++);
      int len = in->read(buffer, binblock);
      checksum = crc32(buffer, len, checksum);
      i += len;
      if(verbose)
	std::cout << "preparing " << std::dec << len;
      len = data_to_sysex(buffer, sysex, len);
      if(verbose)
	std::cout << "/" << len << " bytes binary/sysex (total " << 
	  i << " of " << size << " bytes)" << std::endl;
      block.append(sysex, len);
      send(block);
      if(blockDelay > 0)
	juce::Time::waitForMillisecondCounter(juce::Time::getMillisecondCounter()+blockDelay);
    }

    if(running){
      // last block: package index and checksum
      block = MemoryBlock();
      block.append(header, sizeof(header));
      encodeInt(block, packageIndex++);
      encodeInt(block, checksum);
      send(block);
      if(blockDelay > 0)
	juce::Time::waitForMillisecondCounter(juce::Time::getMillisecondCounter()+blockDelay);

      if(!quiet)
	std::cout << "checksum 0x" << std::hex << checksum << std::endl;

      if(storeSlot >= 0){
	if(!quiet)
	  std::cout << "store slot " << std::hex << storeSlot << std::endl;
	const uint8_t tailer[] =  { MIDI_SYSEX_MANUFACTURER, deviceNum, SYSEX_FIRMWARE_STORE };
	block = MemoryBlock();
	block.append(tailer, sizeof(tailer));
	encodeInt(block, storeSlot);
	send(block);
      }else if(saveName.isNotEmpty()){
	if(!quiet)
	  std::cout << "Saving resource with name: " << saveName << std::endl;
	const uint8_t tailer[] =  { MIDI_SYSEX_MANUFACTURER, deviceNum, SYSEX_FIRMWARE_SAVE };
	block = MemoryBlock();
	block.append(tailer, sizeof(tailer));
	block.append(saveName.toUTF8(), saveName.getNumBytesAsUTF8()+1); // include trailing \0
	send(block);	
      }else if(doRun){
	const uint8_t tailer[] =  { MIDI_SYSEX_MANUFACTURER, deviceNum, SYSEX_FIRMWARE_RUN };
	block = MemoryBlock();
	block.append(tailer, sizeof(tailer));
	send(block);
      }else if(doFlash){
	const uint8_t tailer[] =  { MIDI_SYSEX_MANUFACTURER, deviceNum, SYSEX_FIRMWARE_FLASH };
	block = MemoryBlock();
	block.append(tailer, sizeof(tailer));
	encodeInt(block, flashChecksum);
	send(block);
      }
    }
  }

  void sendErase(){
    if(!quiet){
      std::cout << "Erasing slot " << std::dec << eraseSlot << std::endl;
      if(midiout != NULL)
	std::cout << "\ton MIDI output" << std::endl;
      if(fileout != NULL)
	std::cout << "\tto SysEx file " << fileout->getFullPathName() << std::endl;
    }
    if(fileout != NULL){
      fileout->deleteFile();
      fileout->create();
      out = fileout->createOutputStream();
    }
    const uint8_t header[] = { MIDI_SYSEX_MANUFACTURER, deviceNum, SYSEX_FLASH_ERASE };
    MemoryBlock block;
    block.append(header, sizeof(header));
    encodeInt(block, (uint32_t)eraseSlot);
    send(block);
  }

  void encodeInt(MemoryBlock& block, uint32_t data){
    uint8_t in[4];
    uint8_t out[5];
    in[3] = (uint8_t)data & 0xff;
    in[2] = (uint8_t)(data >> 8) & 0xff;
    in[1] = (uint8_t)(data >> 16) & 0xff;
    in[0] = (uint8_t)(data >> 24) & 0xff;
    int len = data_to_sysex(in, out, 4);
    if(len != 5)
      throw CommandLineException("Error in sysex conversion"); 
    block.append(out, len);
  }

  void stop(){
    if(midiout != NULL)
      midiout->stopBackgroundThread();
    if(out != NULL)
      out->flush();
  }

  void shutdown(){
    running = false;
  }

  juce::String getApplicationName(){
    return "FirmwareSender";
  }
};
 
FirmwareSender* app = NULL;

#ifndef _WIN32
void sigfun(int sig){
  if(!quiet)
    std::cout << "shutting down" << std::endl;
  if(app != NULL)
    app->shutdown();
  (void)signal(SIGINT, SIG_DFL);
}
#endif

int main(int argc, char* argv[]) {
  ScopedJuceInitialiser_GUI scopedJuceGui;
#ifndef _WIN32
  (void)signal(SIGINT, sigfun);
#endif
  int status = 0;
  app = new FirmwareSender();
  try{
    app->configure(argc, argv);
    app->run();
  }catch(const std::exception& exc){
    std::cerr << exc.what() << std::endl;
    status = -1;
  }
  delete app;
  return status;
}
