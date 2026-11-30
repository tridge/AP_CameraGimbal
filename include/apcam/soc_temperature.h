#pragma once
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Most Linux thermal zones use millidegrees. Novatek reports whole degrees
// and SigmaStar TEMP_R prefixes its whole-degree reading with "Temperature ".
enum class SocTemperatureFormat { Millidegrees, Celsius, LabelledCelsius };
inline bool apcam_parse_soc_temperature(const char *text,SocTemperatureFormat format,int *millidegrees)
{
    if(!text || !millidegrees)return false;
    if(format == SocTemperatureFormat::LabelledCelsius) {
        const char prefix[]="Temperature ";
        if(std::strncmp(text,prefix,sizeof(prefix)-1))return false;
        text+=sizeof(prefix)-1;
    }
    errno=0;char *end=nullptr;const long value=std::strtol(text,&end,10);
    if(errno==ERANGE || end==text)return false;
    while(*end && std::isspace(static_cast<unsigned char>(*end)))++end;
    const bool degrees = format != SocTemperatureFormat::Millidegrees;
    const long lower=degrees?-40:-40000,upper=degrees?150:150000;
    if(*end || value<lower || value>upper)return false;
    *millidegrees=int(value)*(degrees?1000:1);
    return true;
}
inline bool apcam_read_soc_temperature(const char *path,SocTemperatureFormat format,int *millidegrees)
{
    FILE *file=std::fopen(path,"r");if(!file)return false;
    char text[64];
    const bool complete=std::fgets(text,sizeof(text),file) && std::fgetc(file)==EOF && !std::ferror(file);
    std::fclose(file);
    return complete && apcam_parse_soc_temperature(text,format,millidegrees);
}
