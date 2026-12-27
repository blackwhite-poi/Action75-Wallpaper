#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace action75 {
struct FieldArcTarget {
  std::array<float,2> point;
  float distance;
};
inline FieldArcTarget fieldArcTarget(std::array<float,2> point,float x,float y) {
  return {point,std::hypot((point[0]-x)*2.667f,point[1]-y)};
}
inline void rankFieldArcTargets(std::vector<FieldArcTarget>& targets,
    const std::vector<std::array<float,2>>& centers,const FieldArcTarget* recent,float x,float y) {
  targets.clear();
  targets.reserve(centers.size()+1);
  for(auto center:centers)targets.push_back(fieldArcTarget(center,x,y));
  if(recent)targets.push_back(*recent);
  // Preserve the exact original comparison and initial sequence, including
  // ties and a duplicated recent point. Only cache each distance once.
  std::sort(targets.begin(),targets.end(),[](const auto& a,const auto& b){return a.distance<b.distance;});
}
} // namespace action75
