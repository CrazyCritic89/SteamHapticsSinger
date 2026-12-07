#pragma once

//Replacement for <unistd.h> used by MSVC builds through the include path of CMake:
//minimal getopt, usleep and sleep, only what main.cpp needs

#include <chrono>
#include <cstring>
#include <thread>

static char* optarg = NULL;
static int optind = 1;

//Same behavior as GNU getopt for short options: arguments can be mixed with options, option arguments can be attached or separate
static int getopt(int argc, char* const argv[], const char* optstring){
	static const char* nextChar = NULL;
	static int skipped = 0;
	char** arguments = const_cast<char**>(argv);

	optarg = NULL;
	if(nextChar == NULL || *nextChar == '\0'){
		//Move arguments that are not options to the end
		while(optind < argc - skipped && (arguments[optind][0] != '-' || arguments[optind][1] == '\0')){
			char* argument = arguments[optind];
			std::memmove(&arguments[optind], &arguments[optind + 1], (argc - optind - 1) * sizeof(char*));
			arguments[argc - 1] = argument;
			++skipped;
		}
		if(optind >= argc - skipped){
			optind = argc - skipped;
			return -1;
		}
		if(std::strcmp(arguments[optind], "--") == 0){
			++optind;
			return -1;
		}
		nextChar = arguments[optind] + 1;
	}

	const char option = *nextChar++;
	const char* description = std::strchr(optstring, option);
	if(description == NULL || option == ':'){
		if(*nextChar == '\0') ++optind;
		return '?';
	}
	if(description[1] == ':'){
		if(*nextChar != '\0'){
			optarg = const_cast<char*>(nextChar);
		}
		else if(optind + 1 < argc - skipped){
			optarg = arguments[++optind];
		}
		else{
			++optind;
			nextChar = NULL;
			return '?';
		}
		++optind;
		nextChar = NULL;
	}
	else if(*nextChar == '\0'){
		++optind;
	}
	return option;
}

static void usleep(unsigned int microseconds){
	std::this_thread::sleep_for(std::chrono::microseconds(microseconds));
}

static void sleep(unsigned int seconds){
	std::this_thread::sleep_for(std::chrono::seconds(seconds));
}
