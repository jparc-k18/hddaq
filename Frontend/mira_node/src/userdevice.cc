
#include "userdevice.h"

#include "kol/koltcp.h"
#include<atomic>
#include<condition_variable>
#include<mutex>
#include<iostream>
#include<fstream>
#include<sstream>
#include<bitset>
#include<cstdio>
#include<cstdlib>
#include<cstdint>
#include<unistd.h>
#include<arpa/inet.h>
#include<sys/types.h>
#include<sys/socket.h>
#include<netinet/in.h>
#include<netinet/tcp.h>
#include<string.h>
#include<thread>
#include<array>
#include<cstring>

#include "control_impl.hh"
#include "socket_helper.hh"
#include "Map.hh"
#include "my_endian.h"

static const unsigned int tcp_port = ESCOMPORT;
//static const unsigned int tcp_port = ERRCVPORT;

DaqMode g_daq_mode  = DM_NORMAL;
std::string nick_name;
char ip[100];

namespace
{

  //maximum datasize by byte unit
  static const int n_header      = 7;
  static const int max_n_word    = n_header+2*16*64 + 64*2;
  static const int max_data_size = sizeof(unsigned int)*max_n_word;

  static const uint32_t RDENA = 0x0001;
  static const int cRDENA = __builtin_popcount(RDENA);
  
  std::string module_num;
  int sock_com  = 0;
  int sock_data = 0;
  int sock_conn = 0;
  bool accept_ready = false;
  bool accepted = false;
  std::mutex mtx;
  std::condition_variable cv;
  
  char selfip[80] = "192.168.1.3";
  //_________________________________________________________________________
  // local function
  //_________________________________________________________________________
  int
  ConnectSocket( char *ip , const uint16_t& port_sel)
  {
    struct sockaddr_in SiTCP_ADDR;
    unsigned int port = port_sel;

    int sock = socket(PF_INET, SOCK_STREAM, IPPROTO_TCP);
    SiTCP_ADDR.sin_family      = AF_INET;
    SiTCP_ADDR.sin_port        = htons((unsigned short int)port);
    SiTCP_ADDR.sin_addr.s_addr = inet_addr(ip);

    struct timeval tv;
    tv.tv_sec  = 3;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (char*)&tv, sizeof(tv));

    int flag = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (char*)&flag, sizeof(flag));

    // Connection
    if(0 > connect(sock, (struct sockaddr*)&SiTCP_ADDR, sizeof(SiTCP_ADDR))){
      close(sock);
      return -1;
    }

    return sock;
  }
  int
  BindSocket(const uint16_t& port_sel)
  {
    struct sockaddr_in SiTCP_ADDR{};
    SiTCP_ADDR.sin_family      = AF_INET;
    SiTCP_ADDR.sin_port        = htons(port_sel);
    SiTCP_ADDR.sin_addr.s_addr = htonl(INADDR_ANY);

    // std::cout<<"ip = "<<std::string(ip)<<std::endl;
    // std::cout<<"port = "<<port<<std::endl;
	
    int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    if(sock<0){
      perror("socket");
      return -1;
    }
    int yes = 1;
    if(::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes))<0){
      perror("setsockopt(SO_REUSEADDR)");
      ::close(sock);
      return -1;
    }
    if(::bind(sock, (struct sockaddr*)&SiTCP_ADDR, sizeof(SiTCP_ADDR))<0){
      perror("bind");
      ::close(sock);
      return -1;
    }
    return sock;
  }

  //_________________________________________________________________________
  void accept_loop(int sock){

    {
      std::lock_guard<std::mutex> lk(mtx);
      accept_ready = true;
    }
    cv.notify_one();
    struct sockaddr_in CLIENT_ADDR;
    socklen_t len = sizeof(CLIENT_ADDR);
    sock_data = accept(sock,(struct sockaddr*)&CLIENT_ADDR,&len);
    std::cout<<"!!!!!!!!!!!!!!!!!!!!!!!!"<<std::endl;
    std::cout<<"!        accept        !"<<std::endl;
    std::cout<<"!!!!!!!!!!!!!!!!!!!!!!!!"<<std::endl;
    accepted = true;
    return;
  }
  
  //_________________________________________________________________________

  int
  receiveNByte(uint8_t* buf, size_t bytes)
  {
    ssize_t receivedBytes = 0;
    while(receivedBytes < bytes) {
      //      std::cout<<"receive NBytes start"<<std::endl;
      ssize_t receivedDataLength = recv(sock_data, buf + receivedBytes,
					bytes - receivedBytes, 0);

      if(receivedDataLength < 0) {
	std::cout<<"recievedDataLength<0 "<<std::endl;
	perror("recv");
	throw std::runtime_error("recv failed");
      }
      receivedBytes += receivedDataLength;
      //      std::cout << "receiveNbyte_: " << std::dec<<receivedDataLength << " bytes are read" << std::endl;
    }
    return receivedBytes;
  }
  //_________________________________________________________________________
  uint32_t
  readAndThrowEfn()
  {
    //    std::cout<<"recieve efn start "<<std::endl;
    uint8_t headerBuf[4];
    if(receiveNByte(headerBuf, 4) < 0) {     
      std::cout << "Receive efn failed" << std::endl;
      throw std::runtime_error("Receive efn failed");
    }
    //    std::cout<<"recieve efn start clear "<<std::endl;
    uint32_t header = Endian::getLittleEndian32(headerBuf);
    bool isHeader = false;
    //    std::cout<<"header : 0x"<<std::hex<<header<<std::endl;
    //    if(header == 7) isHeader = true; //efn=7
    if(header == 12) isHeader = true; //efn=12
    if(isHeader){
      std::string err;
      std::vector<uint8_t> sendbuf;
      sendbuf.resize(4);
      uint32_t v = 1;
      memcpy(sendbuf.data(), &v, 4);
      if(!send_all(sock_data,sendbuf.data(),sendbuf.size(),err)){
	throw std::runtime_error(" send body failed: " + err);
      }
    }else{
      printf("    %08X\n", header);
      throw std::runtime_error("Frame Error : invalid efn");
    }
    return header;
  }

  //_________________________________________________________________________
  uint32_t
  receiveHeader()
  {
    //    std::cout<<"recieve header start "<<std::endl;
    uint8_t headerbuf[4];
    if(receiveNByte(headerbuf, 4) < 0) {     
      throw std::runtime_error("Receive header length failed");
    }
    //    std::cout<<"recieve header start clear "<<std::endl;
    uint32_t header = Endian::getLittleEndian32(headerbuf);
    uint32_t cid = (header >> 22) & 0x3f;

    bool isHeader = false;
    //    std::cout<<"header : 0x"<<std::hex<<header<<std::endl;
    if(cid == 6) isHeader = true;

    if(isHeader) {
     ///cid = 6 : event start
      printf("    %08X\n", header);
      uint8_t nullheaderbuf[16]; /// want to skip 4 words(32bit)
      if(receiveNByte(nullheaderbuf, 16) < 0) {     
	throw std::runtime_error("Receive null header failed");
      }
      std::cout<<"event start"<<std::endl;
    } else {
     ///cid = 0 or else : header or fram error
      printf("    %08X\n", header);
      throw std::runtime_error("Frame Error or RIBF header");      
    }

    return header;
  }

  std::vector<std::array<uint8_t,4>>
  receiveSecondHeader()
  {
    std::vector<uint8_t> headerBuf;
    static const unsigned int buflen = 3*4;
    headerBuf.resize(buflen);
    if(receiveNByte(headerBuf.data(), buflen) < 0) {
      std::cout << "Receive second header failed" << std::endl;
      throw std::runtime_error("Receive second header failed");
    }

    
    if (headerBuf.size() % sizeof(uint32_t) != 0) {
      throw std::runtime_error("headerBuf cannot be divided by 4");
    }
    std::vector<std::array<uint8_t, 4>> headerWords(headerBuf.size() / 4);

    for (std::size_t i = 0; i < headerWords.size(); ++i) {
      std::copy_n(headerBuf.begin() + i * 4, 4, headerWords[i].begin());
    }
    return headerWords; 
  }
  
  //_________________________________________________________________________
  size_t
  receiveData(uint8_t* buf, size_t length)
  {
    return receiveNByte(buf, length);
  }
}
//___________________________________________________________________________
int
get_maxdatasize( void )
{
  return max_data_size;
}

//___________________________________________________________________________
void
open_device( NodeProp& nodeprop )
{
  nick_name = nodeprop.getNickName();
  static const std::string& func_name(nick_name+" [::"+__func__+"()]");

  // update DAQ mode
  g_daq_mode = nodeprop.getDaqMode();

  // load parameters
  std::string reg_dir;
  const int argc = nodeprop.getArgc();
  for( int i=0; i<argc; ++i ){
    std::string arg = nodeprop.getArgv(i);
    std::istringstream iss;
    if( arg.substr(0,11) == "--sitcp-ip=" ){
      iss.str( arg.substr(11) );
      iss >> ip;
    }
    if( arg.substr(0,13) == "--module-num=" ){
      iss.str( arg.substr(13) );
      iss >> module_num;
    }
  }

  while(true){
    try{
      std::cout<<"init start"<<std::endl;
      fpwrite(ip,0,0,"rdena",RDENA);
      for(int i = 0; i<12; i++){
	fpwrite(ip,0,i,"dellen",0x2006);
	
	csrwrite(ip,0,i,"misc",0x04);
	csrwrite(ip,0,i,"fastdiff",127);
	csrwrite(ip,0,i,"stretch",10);
	csrwrite(ip,0,i,"bleeder",0);
	csrwrite(ip,0,i,"thresh",100);
	csrwrite(ip,0,i,"trapezflat",63);
	csrwrite(ip,0,i,"trapezrise",127);
	csrwrite(ip,0,i,"trapezscale",7);	
	csrwrite(ip,0,i,"decimation",1);
	csrwrite(ip,0,i,"trapezdelay",20);
	csrwrite(ip,0,i,"monitorsw",0);
	csrwrite(ip,0,i,"tau",1000);
	csrwrite(ip,0,i,"blrspeed",10000);
	csrwrite(ip,0,i,"blrwait",255);
	csrwrite(ip,0,i,"random",0);
	csrwrite(ip,0,i,"dsfactor",0);

	fpwrite(ip,0,i,"monitor",1);
	pgaconfig(ip,10);
      }
      break;
    }catch(const std::exception& e){
      send_error_message(e.what());
      ::sleep(1);
    }
  }

  std::cout<<"Num of ch = "<<cRDENA<<std::endl;
  //  getchar();

  
  //Connection check -----------------------------------------------
  while(0 > (sock_com = ConnectSocket(ip,ESCOMPORT) )){
    std::ostringstream oss;
    oss << func_name << " Connection fail : " << ip;
    send_error_message( oss.str() );
    std::cerr << oss.str() << std::endl;
  }

  close(sock_com);

  return;
}

//______________________________________________________________________________
void
init_device( NodeProp& nodeprop )
{
  static const std::string& func_name(nick_name+" [::"+__func__+"()]");

  // update DAQ mode
  //g_daq_mode = DM_NORMAL;
  g_daq_mode = nodeprop.getDaqMode();
  
  //  event_num = 0;

 
  switch(g_daq_mode){
  case DM_NORMAL:
    {
      fpwrite(ip,0,0,"rdena",RDENA);
      for(int i = 0; i<12; i++){
	fpwrite(ip,0,i,"dellen",0x2006); 

	csrwrite(ip,0,i,"misc",0x04);
	csrwrite(ip,0,i,"fastdiff",127);
	csrwrite(ip,0,i,"stretch",10);
	csrwrite(ip,0,i,"bleeder",0);
	csrwrite(ip,0,i,"thresh",100);
	csrwrite(ip,0,i,"trapezflat",63);
	csrwrite(ip,0,i,"trapezrise",127);
	csrwrite(ip,0,i,"trapezscale",7);	
	csrwrite(ip,0,i,"decimation",1);
	csrwrite(ip,0,i,"trapezdelay",20);
	csrwrite(ip,0,i,"monitorsw",0);
	csrwrite(ip,0,i,"tau",1000);
	csrwrite(ip,0,i,"blrspeed",10000);
	csrwrite(ip,0,i,"blrwait",255);
	csrwrite(ip,0,i,"random",0);
	csrwrite(ip,0,i,"dsfactor",0);


      }
      fpwrite(ip,0,0,"monitor",0x1);
      pgaconfig(ip,10);

      ////////////////making server socket and witing connection
    
      if(0 > (sock_conn = BindSocket(ERRCVPORT))){
	std::cout<<"bind fail"<<std::endl;
	perror("bind");
	close(sock_conn);
	return;
      }

      if(0 > listen(sock_conn, 16)){
	std::cout<<"listen fail"<<std::endl;
	perror("listen");
	close(sock_conn);
	return;
      }
      std::cout<<"sock_conn : "<<sock_conn<<std::endl;      

      {
	std::lock_guard<std::mutex> lk(mtx);
	accept_ready = false;
      }
      
      std::thread th(accept_loop, sock_conn);

      {
	std::unique_lock<std::mutex> lk(mtx);
	cv.wait(lk, []{return accept_ready;});
      }      
      
      try{
	std::vector<uint8_t> buf = sendcom(ip,ESCOMPORT,ES_GET_CONFIG,"");
	// std::cout<<"get config"<<std::endl;
	Resp428 resp = unpack_resp(buf,buf.size());

	// std::cout<<"erhost before = "<<resp.erhost.data()<<std::endl;
	// std::cout<<"erport before= "<<resp.erport<<std::endl;
	std::memcpy(resp.erhost.data(),selfip,sizeof(selfip));
	std::string payload = pack_resp(resp);

	sendcom(ip,ESCOMPORT,ES_SET_CONFIG,payload);
	::usleep(500000);
	std::vector<uint8_t> getbuf = sendcom(ip,ESCOMPORT,ES_GET_CONFIG,"");
	// std::cout<<"-----------------"<<std::endl;
	// std::cout<<"get config second"<<std::endl;
	// std::cout<<"-----------------"<<std::endl;
		
	Resp428 respsecond = unpack_resp(getbuf,getbuf.size());
 	// std::cout<<"finish unpack"<<std::endl;
	// std::cout<<"efid  : "<<respsecond.efid<<std::endl;
	// std::cout<<"runnumber : "<<respsecond.runnumber<<std::endl;
	// std::cout<<"erport : "<<std::dec<<respsecond.erport<<std::endl;
	// std::cout<<"comport : "<<std::dec<<respsecond.comport<<std::endl;
	// std::cout<<"erhost : "<<respsecond.erhost.data()<<std::endl;
	// std::cout<<"mtdir : "<<respsecond.mtdir.data()<<std::endl;
	// std::cout<<"connect : "<<respsecond.connect<<std::endl;
		
	std::vector<uint8_t> evtnbuf = sendcom(ip,ESCOMPORT,ES_GET_EVTN,"");
	// std::cout<<"evtn  = ";
	// for(auto i : evtnbuf){
	//   std::cout<<std::hex<<static_cast<int>(i)<<".";
	// }
	// std::cout<<std::endl;
	// std::vector<uint8_t> runstatbuf = sendcom(ip,ESCOMPORT,ES_GET_RUNSTAT,"");
	// std::cout<<"runstat  = ";
	// for(auto i : runstatbuf){
	//   std::cout<<std::hex<<static_cast<int>(i)<<".";
	// }
	// std::cout<<std::endl;
	::usleep(500000);
	//	while (!accepted){
	std::vector<uint8_t> nsstabuf = sendcom(ip,ESCOMPORT,ES_RUN_NSSTA,""); // after this command, client will attempt to connect server
	// std::cout<<"nssta  = ";
	// for(auto i : nsstabuf){
	//   std::cout<<std::hex<<static_cast<int>(i)<<".";
	// }
	// std::cout<<std::endl;
	//   ::usleep(1000000);
	// }
	fpwrite(ip,0,0,"trigsrc",0x00000010); // trig selctor   
	std::cout<<"daq com is finished"<<std::endl;
      }catch(std::exception &e){
	send_error_message(e.what());
	std::cout<<"DAQ COMAND error : "<<e.what()<<std::endl;
	return;
      }
      //      ::usleep(500000);
      ::usleep(500000);
      th.join();
      {
	std::ostringstream oss;
	oss << func_name << "All Connection done : " << ip;
	send_normal_message( oss.str() );
	std::cout<<oss.str()<<std::endl;
      }
      readAndThrowEfn();
      
      return;
    }
  case DM_DUMMY:
    {
      fpwrite(ip,0,0,"rdena",0x0001);
      for(int i = 0; i<12; i++){
	fpwrite(ip,0,i,"dellen",0x1006);

	csrwrite(ip,0,i,"misc",0x04);
	csrwrite(ip,0,i,"fastdiff",127);
	csrwrite(ip,0,i,"stretch",10);
	csrwrite(ip,0,i,"bleeder",0);
	csrwrite(ip,0,i,"thresh",100);
	csrwrite(ip,0,i,"trapezflat",63);
	csrwrite(ip,0,i,"trapezrise",127);
	csrwrite(ip,0,i,"trapezscale",7);	
	csrwrite(ip,0,i,"decimation",1);
	csrwrite(ip,0,i,"trapezdelay",20);
	csrwrite(ip,0,i,"monitorsw",0);
	csrwrite(ip,0,i,"tau",1000);
	csrwrite(ip,0,i,"blrspeed",10000);
	csrwrite(ip,0,i,"blrwait",255);
	csrwrite(ip,0,i,"random",0);
	csrwrite(ip,0,i,"dsfactor",0);

	fpwrite(ip,0,i,"monitor",1);
	pgaconfig(ip,10);
      }

      return;
    }
  default:
    return;
}

}

//______________________________________________________________________________
void
finalize_device( NodeProp& nodeprop )
{
  // const std::string& nick_name(nodeprop.getNickName());
  // const std::string& func_name(nick_name+" [::"+__func__+"()]");
  
  sendcom(ip,ESCOMPORT,ES_RUN_STOP,"");

  /////clean up/////

  //  while(true){
  unsigned int* trush;
  try{
    uint32_t header = receiveHeader();
    std::vector<std::array<uint8_t,4>> secondheader = receiveSecondHeader();
    uint32_t dataSize = (Endian::getLittleEndian32(secondheader[0].data()) & 0x1ffff)*2 - 4*3 ; // byte only WF inf = 0x1000
    // size_t receivedDataLength = receiveData(reinterpret_cast<uint8_t*>(trush),
    // 					    static_cast<size_t>(dataSize));
    
  }catch(...){
    std::cout << "clean up" << std::endl;
  }
  
  usleep(5000000);  
  size_t ret_data = -1;
  size_t ret_conn = -1;
  if(sock_data >= 0) {
    ret_data = close(sock_data);
  }

  if(sock_conn >= 0) {
    ret_conn = close(sock_conn);
  }

  std::cout << "finalize_device() [data]" << ret_data<< std::endl;
  std::cout << "finalize_device() [conn]" << ret_conn<< std::endl;
  //  usleep(10000000);
  return;
}

//______________________________________________________________________________
void
close_device( NodeProp& nodeprop )
{
  // const std::string& nick_name(nodeprop.getNickName());
  // const std::string& func_name(nick_name+" [::"+__func__+"()]");
  return;
}

//______________________________________________________________________________
int
wait_device( NodeProp& nodeprop )
/*
  return -1: TIMEOUT or FAST CLEAR -> continue
  return  0: TRIGGED -> go read_device
*/
{
  const std::string& nick_name(nodeprop.getNickName());
  const std::string& func_name(nick_name+" [::"+__func__+"()]");

  std::cout<<func_name<<std::endl;
  switch(g_daq_mode){
  case DM_NORMAL:
    {
      return 0;
    }
  case DM_DUMMY:
    {
      usleep(200000);
      return 0;
    }
  default:
    return 0;
  }

}

//______________________________________________________________________________
int
read_device( NodeProp& nodeprop, unsigned int* data, int& len )
/*
  return -1: Do Not Send data to EV
  return  0: Send data to EV
*/
{
  const std::string& nick_name(nodeprop.getNickName());
  const std::string& func_name(nick_name+" [::"+__func__+"()]");
  switch(g_daq_mode){
  case DM_NORMAL:
    {
      try {
	std::cout<<func_name<<" : recv start"<<std::endl;

        uint32_t header = receiveHeader();
	std::cout<<"First Header clear"<<std::endl;
	uint32_t dataSizeall = header & 0x1ffff;
	uint8_t spillNumber = 0x0000; // now null	
	uint8_t eventNumber = 0x0000; // now null

	Endian::setLittleEndian32(data, 0x41544144);
        data++;	
        Endian::setLittleEndian32(data, dataSizeall);
        data++;	
        Endian::setLittleEndian32(data, 0x00000000);
        data++;	
        Endian::setLittleEndian32(data, spillNumber << 3 | eventNumber);
        data++;

	std::vector<std::array<uint8_t,4>> secondheader = receiveSecondHeader();
	uint32_t dataSize = (Endian::getLittleEndian32(secondheader[0].data()) & 0x1ffff)*2 - 4*3 ; // byte only WF inf = 0x1000
	uint32_t ch = (Endian::getLittleEndian32(secondheader[2].data()) >> 8 ) & 0x3f;
	
	std::cout<<"Second Header clear"<<std::endl;

        Endian::setLittleEndian32(data, 0x4152494d);
        data++;
	Endian::setLittleEndian32(data, ch);
        data++;
	Endian::setLittleEndian32(data, dataSize);
        data++;
	
        size_t receivedDataLength = receiveData(reinterpret_cast<uint8_t*>(data),
                                                 static_cast<size_t>(dataSize));
        if(receivedDataLength != dataSize) {
	  std::cerr << "receiveData failed" << std::endl;
	  return -1;
        }

	data += dataSize/4;
        len = dataSize/4 + 7;
	
	for(int i=1; i<cRDENA; ++i) {
	  secondheader = receiveSecondHeader();
	  dataSize = (Endian::getLittleEndian32(secondheader[0].data()) & 0x1ffff)*2 - 4*3 ; // byte only WF inf = 0x1000
	  ch = (Endian::getLittleEndian32(secondheader[2].data()) >> 8 ) & 0x3f;
	  	  
	  Endian::setLittleEndian32(data, 0x4152494d);
	  data++;
	  Endian::setLittleEndian32(data, ch);
	  data++;
	  Endian::setLittleEndian32(data, dataSize);
	  data++;
	  
	  receivedDataLength = receiveData(reinterpret_cast<uint8_t*>(data),
						  static_cast<size_t>(dataSize));
	  if(receivedDataLength != dataSize) {
	    std::cerr << "receiveData failed" << std::endl;
	    return -1;
	  }
	  len += dataSize/4 + 3;
	  
	}
	
        return 1;
      }catch(std::exception &e) {
        std::cout << e.what() << std::endl;
        return -1;
      }

    }
  case DM_DUMMY:
    {
      len = 0;
      return 0;
    }
  default:
    len = 0;
    return 0;
  
  }
}
