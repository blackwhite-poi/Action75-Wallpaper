#include "FieldArcTargets.h"
#include <nlohmann/json.hpp>
#include <cstring>
#include <fstream>
#include <iostream>
#include <optional>
#include <random>
#include <vector>
using namespace action75;
using Point=std::array<float,2>;
struct Request {float x,y;std::optional<Point> recent;};
struct ArcSet {std::array<Point,3> points{};unsigned count{};};
std::vector<Point> oldRank(const std::vector<Point>& centers,const Request& r){
    std::vector<Point> targets=centers;
    if(r.recent)targets.push_back(*r.recent);
    std::sort(targets.begin(),targets.end(),[&](auto a,auto b){
      return std::hypot((a[0]-r.x)*2.667f,a[1]-r.y)<std::hypot((b[0]-r.x)*2.667f,b[1]-r.y);});
    return targets;
}
ArcSet oldArc(const std::vector<Point>& centers,const Request& r){
    const auto targets=oldRank(centers,r);
    ArcSet result;
    if(r.recent&&std::hypot(((*r.recent)[0]-r.x)*2.667f,(*r.recent)[1]-r.y)>.04f)
      result.points[result.count++]=*r.recent;
    for(auto target:targets){
      float distance=std::hypot((target[0]-r.x)*2.667f,target[1]-r.y);
      if(distance<.04f)continue;
      result.points[result.count++]=target;if(result.count==3)break;
    }
    return result;
}
ArcSet newArc(const std::vector<Point>& centers,const Request& r,std::vector<FieldArcTarget>& scratch) {
    const auto last=r.recent?fieldArcTarget(*r.recent,r.x,r.y):FieldArcTarget{};
    rankFieldArcTargets(scratch,centers,r.recent?&last:nullptr,r.x,r.y);
    ArcSet result;
    if(r.recent&&last.distance>.04f)result.points[result.count++]=*r.recent;
    for(const auto& target:scratch){
      if(target.distance<.04f)continue;
      result.points[result.count++]=target.point;if(result.count==3)break;
    }
    return result;
}
std::vector<Request> requests(const std::vector<Point>& centers) {
    std::mt19937 rng(14575);
    auto r=[&]{return float(rng()&0xffffff)/16777216.f;};
    std::vector<Request> out;
    for(unsigned i=0;i<2048;++i){
      Point xy=i%3==0?centers[i%centers.size()]:Point{r(),r()};
      Request q{xy[0],xy[1],std::nullopt};
      if(i%2)q.recent=i%5==0?xy:centers[(i*97)%centers.size()];
      out.push_back(q);
    }
    return out;
}
bool verify(const std::vector<Point>& centers,const std::vector<Request>& reqs){
    std::vector<FieldArcTarget> scratch;
    for(const auto& q:reqs){
      const auto ranked=oldRank(centers,q);
      const auto old=oldArc(centers,q),now=newArc(centers,q,scratch);
      if(old.count!=now.count||std::memcmp(old.points.data(),now.points.data(),sizeof(old.points))||ranked.size()!=scratch.size())return false;
      for(size_t i=0;i<ranked.size();++i){
        if(std::memcmp(ranked[i].data(),scratch[i].point.data(),sizeof(Point)))return false;
        const auto expected=std::hypot((ranked[i][0]-q.x)*2.667f,ranked[i][1]-q.y);
        if(std::memcmp(&expected,&scratch[i].distance,sizeof(float)))return false;
      }
    }
    return true;
}
int main(int argc,char** argv){
    if(argc!=2)return 1;
    std::ifstream in(argv[1]);const auto layout=nlohmann::json::parse(in);
    std::vector<Point> centers;
    for(const auto& k:layout.at("keys"))
      centers.push_back({k.at("centerPx").at("x").get<float>()/1920,
                         k.at("centerPx").at("y").get<float>()/720});
    if(centers.size()!=84)return 2;
    auto events=requests(centers);
    if(!verify(centers,events))return 3;
    // Independent held-out symmetric layout, duplicate points, threshold cases,
    // and massive finite coordinates whose robust hypot can overflow to inf.
    std::vector<Point> adversarial;
    for(unsigned y=0;y<7;++y)for(unsigned x=0;x<12;++x)adversarial.push_back({float(x)/11,float(y)/6});
    adversarial[0]=adversarial[1]={1e38f,1e38f};
    adversarial[2]={-0.f,0.f};adversarial[3]={0.f,-0.f};
    auto extra=requests(adversarial);extra.push_back({.5f,.5f,Point{.5f,.54f}});
    extra.push_back({0,0,Point{0,.04f}});
    if(!verify(adversarial,extra))return 4;
    std::cout<<"PASS "<<events.size()+extra.size()<<" exact full-rank + selected-arc checks\n";
    return 0;
}
