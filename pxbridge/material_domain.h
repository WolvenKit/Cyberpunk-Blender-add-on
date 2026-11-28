#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numeric>
#include <set>
#include <map>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace domain {
using Point = std::array<double, 2>;
using Ring = std::vector<int>;
using Triangle = std::array<int, 3>;

// A signed big integer, exact for the IEEE-754 dyadics of the orientation fallback
struct Integer {
  std::vector<std::uint32_t> words;
  int sign = 0;
  void trim() { while (!words.empty() && words.back() == 0) words.pop_back(); if (words.empty()) sign = 0; }
};
inline int compare(const Integer& a, const Integer& b) {
  if (a.words.size() != b.words.size()) return a.words.size() < b.words.size() ? -1 : 1;
  for (auto i = a.words.size(); i--;) if (a.words[i] != b.words[i]) return a.words[i] < b.words[i] ? -1 : 1;
  return 0;
}
inline Integer add(Integer a, Integer b) {
  if (!a.sign) return b; if (!b.sign) return a;
  if (a.sign == b.sign) {
    a.words.resize(std::max(a.words.size(), b.words.size()) + 1, 0);
    std::uint64_t carry = 0;
    for (std::size_t i = 0; i < a.words.size(); ++i) {
      auto sum = std::uint64_t(a.words[i]) + (i < b.words.size() ? b.words[i] : 0) + carry;
      a.words[i] = std::uint32_t(sum); carry = sum >> 32;
    }
  } else {
    if (compare(a, b) < 0) std::swap(a, b);
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < a.words.size(); ++i) {
      auto sub = (i < b.words.size() ? std::uint64_t(b.words[i]) : 0) + borrow;
      auto old = std::uint64_t(a.words[i]); a.words[i] = std::uint32_t(old - sub); borrow = old < sub;
    }
  }
  a.trim(); return a;
}
inline Integer subtract(Integer a, Integer b) { b.sign = -b.sign; return add(a, b); }
inline Integer multiply(const Integer& a, const Integer& b) {
  Integer r; r.sign = a.sign * b.sign; r.words.resize(a.words.size() + b.words.size(), 0);
  for (std::size_t i = 0; i < a.words.size(); ++i) {
    std::uint64_t carry = 0;
    for (std::size_t j = 0; j < b.words.size(); ++j) {
      auto value = std::uint64_t(a.words[i]) * b.words[j] + r.words[i+j] + carry;
      r.words[i+j] = std::uint32_t(value); carry = value >> 32;
    }
    if (!b.words.empty()) r.words[i+b.words.size()] = std::uint32_t(carry);
  }
  r.trim(); return r;
}
inline int exponent(double x) {
  std::uint64_t bits; std::memcpy(&bits, &x, sizeof(bits));
  int e = int((bits >> 52) & 2047); return e ? e - 1023 - 52 : -1074;
}
inline Integer dyadic(double x, int base) {
  std::uint64_t bits; std::memcpy(&bits, &x, sizeof(bits));
  auto mantissa = bits & ((std::uint64_t(1) << 52) - 1);
  if ((bits >> 52) & 2047) mantissa |= std::uint64_t(1) << 52;
  Integer r; if (!mantissa) return r; r.sign = bits >> 63 ? -1 : 1;
  auto shift = exponent(x) - base; auto word = shift / 32; auto offset = shift % 32;
  r.words.resize(word + 3, 0);
  auto low = std::uint64_t(std::uint32_t(mantissa)) << offset;
  auto high = std::uint64_t(mantissa >> 32) << offset;
  r.words[word] = std::uint32_t(low); r.words[word+1] = std::uint32_t((low >> 32) | high);
  r.words[word+2] = std::uint32_t(high >> 32); r.trim(); return r;
}
inline int orient(const Point& a, const Point& b, const Point& c) {
  // Axis-aligned determinants have exact signs from coordinate ordering alone.
  if (b[0] == a[0]) return -((b[1] > a[1]) - (b[1] < a[1])) * ((c[0] > a[0]) - (c[0] < a[0]));
  if (b[1] == a[1]) return ((b[0] > a[0]) - (b[0] < a[0])) * ((c[1] > a[1]) - (c[1] < a[1]));
  if (c == a || c == b) return 0;
  auto x = (b[0]-a[0]) * (c[1]-a[1]), y = (b[1]-a[1]) * (c[0]-a[0]);
  auto determinant = x-y;
  if (std::isfinite(determinant) && std::abs(determinant) > 16 * std::numeric_limits<double>::epsilon() * (std::abs(x)+std::abs(y)))
    return determinant > 0 ? 1 : -1;
  int base = std::min({exponent(a[0]), exponent(a[1]), exponent(b[0]), exponent(b[1]), exponent(c[0]), exponent(c[1])});
  auto ax = dyadic(a[0], base), ay = dyadic(a[1], base);
  return subtract(multiply(subtract(dyadic(b[0],base),ax),subtract(dyadic(c[1],base),ay)),
                  multiply(subtract(dyadic(b[1],base),ay),subtract(dyadic(c[0],base),ax))).sign;
}
inline bool on(const Point& a, const Point& b, const Point& p) {
  return orient(a,b,p)==0 && p[0]>=std::min(a[0],b[0]) && p[0]<=std::max(a[0],b[0])
    && p[1]>=std::min(a[1],b[1]) && p[1]<=std::max(a[1],b[1]);
}
inline bool intersects(const Point& a, const Point& b, const Point& c, const Point& d) {
  if (std::max(a[0],b[0]) < std::min(c[0],d[0]) || std::max(c[0],d[0]) < std::min(a[0],b[0])
      || std::max(a[1],b[1]) < std::min(c[1],d[1]) || std::max(c[1],d[1]) < std::min(a[1],b[1])) return false;
  int ab_c=orient(a,b,c), ab_d=orient(a,b,d), cd_a=orient(c,d,a), cd_b=orient(c,d,b);
  return (ab_c*ab_d<0 && cd_a*cd_b<0) || (!ab_c && on(a,b,c)) || (!ab_d && on(a,b,d))
      || (!cd_a && on(c,d,a)) || (!cd_b && on(c,d,b));
}
inline long double area(const Ring& ring, const std::vector<Point>& p) {
  long double result=0; const auto& origin=p[ring[0]];
  for (std::size_t i=1;i+1<ring.size();++i) {
    const auto &a=p[ring[i]], &b=p[ring[i+1]];
    result+=(static_cast<long double>(a[0])-origin[0])*(static_cast<long double>(b[1])-origin[1])
      -(static_cast<long double>(a[1])-origin[1])*(static_cast<long double>(b[0])-origin[0]);
  }
  return result/2;
}
inline int containment(const Point& q, const Ring& ring, const std::vector<Point>& p) {
  int winding=0;
  for (std::size_t i=0;i<ring.size();++i) {
    const auto &a=p[ring[i]], &b=p[ring[(i+1)%ring.size()]];
    if (on(a,b,q)) return 0;
    if (a[1]<=q[1] && b[1]>q[1] && orient(a,b,q)>0) ++winding;
    if (a[1]>q[1] && b[1]<=q[1] && orient(a,b,q)<0) --winding;
  }
  return winding ? 1 : -1;
}

struct Prepared {
  std::vector<Point> points;
  std::vector<int> mapping, representatives;
  std::vector<Ring> rings;
  std::vector<Triangle> triangles;
  std::vector<std::array<double,3>> aliases;
};

inline Prepared prepare(const std::string& panel, const std::vector<Point>& points,
                        const std::vector<Ring>& input, const std::vector<std::string>& features, double tolerance) {
  auto fail=[&](const std::string& reason,int a=-1,int b=-1) {
    std::string message="panel="+panel+" "+reason;
    if (a>=0) message+=" feature="+features[a]; if (b>=0) message+=" other_feature="+features[b];
    throw std::invalid_argument(message);
  };
  if (panel.empty() || input.empty() || features.size()!=points.size()) fail("Missing domain/source identity");
  if (!std::isfinite(tolerance) || tolerance<0 || tolerance>1e-8) fail("Normalization bound must be within 0..1e-8 metres");
  for (const auto& p:points) if (!std::isfinite(p[0]) || !std::isfinite(p[1])) fail("Nonfinite domain coordinate");
  Prepared out; out.mapping.resize(points.size(),-1);
  std::vector<int> ownership(points.size(),-1);
  // Validate indices and original intersections before changing a coordinate's owner.
  for (std::size_t r=0;r<input.size();++r) {
    if (input[r].size()<3) fail("Boundary has fewer than three vertices");
    for (int v:input[r]) {
      if (v<0 || std::size_t(v)>=points.size()) fail("Invalid boundary vertex index");
      if (ownership[v]>=0) fail("Repeated boundary vertex",v);
      ownership[v]=int(r);
    }
  }
  // Edges of one ring joined only through coincident anchors within the normalization
  // bound are adjacent once normalized, so their shared point is not a crossing.
  std::vector<std::vector<double>> along(input.size());
  for (std::size_t r=0;r<input.size();++r) {
    along[r].assign(input[r].size()+1,0.);
    for (std::size_t i=0;i<input[r].size();++i) {
      const auto& p=points[input[r][i]]; const auto& q=points[input[r][(i+1)%input[r].size()]];
      along[r][i+1]=along[r][i]+std::hypot(q[0]-p[0],q[1]-p[1]);
    }
  }
  for (std::size_t r=0;r<input.size();++r) for (std::size_t s=r;s<input.size();++s)
    for (std::size_t i=0;i<input[r].size();++i) for (std::size_t j=(r==s?i+1:0);j<input[s].size();++j) {
      if (r==s && (j==i+1 || (i==0 && j+1==input[r].size()))) continue;
      if (r==s && (along[r][j]-along[r][i+1]<=tolerance || along[r].back()-along[r][j+1]+along[r][i]<=tolerance)) continue;
      int a=input[r][i],b=input[r][(i+1)%input[r].size()],c=input[s][j],d=input[s][(j+1)%input[s].size()];
      if (intersects(points[a],points[b],points[c],points[d])) fail("Boundary intersection",a,c);
    }
  for (const auto& original:input) {
    Ring kept;
    for (int v:original) {
      int representative=kept.empty()?v:kept.back();
      double movement=std::hypot(points[v][0]-points[representative][0],points[v][1]-points[representative][1]);
      if (!kept.empty() && movement<=tolerance) { out.mapping[v]=representative; out.aliases.push_back({double(v),double(representative),movement}); }
      else { kept.push_back(v); out.mapping[v]=v; }
    }
    if (kept.size()>1) {
      int last=kept.back(),first=kept.front(); double movement=std::hypot(points[last][0]-points[first][0],points[last][1]-points[first][1]);
      if (movement<=tolerance) {
        for (int v:original) if (out.mapping[v]==last) {
          double total=std::hypot(points[v][0]-points[first][0],points[v][1]-points[first][1]);
          if (total>tolerance) fail("Normalization would exceed its displacement bound",v,first);
          out.mapping[v]=first;
        }
        out.aliases.push_back({double(last),double(first),movement}); kept.pop_back();
      }
    }
    if (kept.size()<3 || area(kept,points)==0) fail("Degenerate normalized boundary",kept.empty()?-1:kept.front());
    out.rings.push_back(kept);
  }
  // Normalization must not create a crossing, touch, or overlapping boundary.
  for (std::size_t r=0;r<out.rings.size();++r) for (std::size_t s=r;s<out.rings.size();++s)
    for (std::size_t i=0;i<out.rings[r].size();++i) for (std::size_t j=(r==s?i+1:0);j<out.rings[s].size();++j) {
      if (r==s && (j==i+1 || (i==0 && j+1==out.rings[r].size()))) continue;
      int a=out.rings[r][i],b=out.rings[r][(i+1)%out.rings[r].size()],c=out.rings[s][j],d=out.rings[s][(j+1)%out.rings[s].size()];
      if (intersects(points[a],points[b],points[c],points[d])) fail("Normalization invalidated boundary topology",a,c);
    }
  // All points belong to a boundary at this compilation stage.
  for (std::size_t i=0;i<points.size();++i) {
    if (out.mapping[i]<0) fail("Unowned domain coordinate",int(i));
    if (out.mapping[i]==int(i)) { out.representatives.push_back(int(i)); out.points.push_back(points[i]); }
  }
  for (std::size_t h=1;h<out.rings.size();++h) {
    if (containment(points[out.rings[h][0]],out.rings[0],points)!=1) fail("Cutout is outside its outer loop",out.rings[h][0]);
    for (std::size_t k=1;k<h;++k)
      if (containment(points[out.rings[h][0]],out.rings[k],points)>=0 || containment(points[out.rings[k][0]],out.rings[h],points)>=0)
        fail("Nested cutouts are unsupported",out.rings[h][0],out.rings[k][0]);
  }
  if (area(out.rings[0],points)<0) std::reverse(out.rings[0].begin(),out.rings[0].end());
  for (std::size_t i=1;i<out.rings.size();++i) if (area(out.rings[i],points)>0) std::reverse(out.rings[i].begin(),out.rings[i].end());
  auto inDomain=[&](const Point& q) {
    if (containment(q,out.rings[0],points)<0) return false;
    for (std::size_t h=1;h<out.rings.size();++h) if (containment(q,out.rings[h],points)>0) return false;
    return true;
  };
  Ring polygon=out.rings[0]; std::vector<std::array<int,2>> bridges;
  for (std::size_t h=1;h<out.rings.size();++h) {
    const auto& hole=out.rings[h]; std::size_t hv=0;
    for (std::size_t j=1;j<hole.size();++j) if (points[hole[j]][0]>points[hole[hv]][0]) hv=j;
    int a=hole[hv]; std::size_t chosen=polygon.size(); double best=std::numeric_limits<double>::infinity();
    for (std::size_t j=0;j<polygon.size();++j) {
      int b=polygon[j]; bool visible=true;
      for (const auto& ring:out.rings) for (std::size_t k=0;k<ring.size();++k) {
        int c=ring[k],d=ring[(k+1)%ring.size()]; if (c==a || d==a || c==b || d==b) continue;
        if (intersects(points[a],points[b],points[c],points[d])) visible=false;
      }
      for (const auto& bridge:bridges) if (bridge[0]!=a && bridge[1]!=a && bridge[0]!=b && bridge[1]!=b
          && intersects(points[a],points[b],points[bridge[0]],points[bridge[1]])) visible=false;
      Point middle{points[a][0]/2+points[b][0]/2,points[a][1]/2+points[b][1]/2};
      if (!visible || !inDomain(middle)) continue;
      double distance=std::hypot(points[a][0]-points[b][0],points[a][1]-points[b][1]);
      if (distance<best) { best=distance; chosen=j; }
    }
    if (chosen==polygon.size()) fail("No legal cutout bridge",a);
    Ring path; path.insert(path.end(),polygon.begin(),polygon.begin()+chosen+1);
    for (std::size_t j=0;j<=hole.size();++j) path.push_back(hole[(hv+j)%hole.size()]);
    path.insert(path.end(),polygon.begin()+chosen,polygon.end()); bridges.push_back({a,polygon[chosen]}); polygon.swap(path);
  }
  while (polygon.size()>3) {
    bool found=false;
    for (std::size_t i=0;i<polygon.size();++i) {
      int a=polygon[(i+polygon.size()-1)%polygon.size()],b=polygon[i],c=polygon[(i+1)%polygon.size()];
      if (orient(points[a],points[b],points[c])<=0) continue;
      bool blocked=false;
      for (int v:polygon) {
        if (v==a || v==b || v==c) continue;
        if (orient(points[a],points[b],points[v])>=0 && orient(points[b],points[c],points[v])>=0
            && orient(points[c],points[a],points[v])>=0) { blocked=true; break; }
      }
      if (blocked) continue;
      for (std::size_t j=0;j<polygon.size();++j) {
        int u=polygon[j],v=polygon[(j+1)%polygon.size()]; if (u==a || v==a || u==c || v==c) continue;
        if (intersects(points[a],points[c],points[u],points[v])) { blocked=true; break; }
      }
      if (blocked) continue;
      out.triangles.push_back({a,b,c}); polygon.erase(polygon.begin()+i); found=true; break;
    }
    if (!found) fail("Constrained triangulation cannot resolve boundary",polygon.front());
  }
  if (polygon.size()!=3 || orient(points[polygon[0]],points[polygon[1]],points[polygon[2]])<=0)
    fail("Degenerate final constrained triangle",polygon.front());
  out.triangles.push_back({polygon[0],polygon[1],polygon[2]});
  // Every noncollapsed boundary edge must appear exactly once; no interval may disappear.
  for (const auto& ring:out.rings) for (std::size_t i=0;i<ring.size();++i) {
    int a=ring[i],b=ring[(i+1)%ring.size()],count=0;
    for (const auto& tri:out.triangles) for (int k=0;k<3;++k)
      if ((tri[k]==a && tri[(k+1)%3]==b) || (tri[k]==b && tri[(k+1)%3]==a)) ++count;
    if (count!=1) fail("Triangulation lost an authored boundary edge",a,b);
  }
  std::vector<int> compact(points.size(),-1);
  for (std::size_t i=0;i<out.representatives.size();++i) compact[out.representatives[i]]=int(i);
  for (auto& v:out.mapping) v=compact[v];
  for (auto& ring:out.rings) for (auto& v:ring) v=compact[v];
  for (auto& tri:out.triangles) for (auto& v:tri) v=compact[v];
  return out;
}

inline Prepared weld(const std::string& panel, const std::vector<Point>& points,
    const std::vector<Triangle>& triangles, const std::vector<int>& priorities, double tolerance) {
  if (priorities.size()!=points.size() || !std::isfinite(tolerance) || tolerance<0 || tolerance>1e-5)
    throw std::invalid_argument("panel="+panel+" invalid material normalization contract");
  for (const auto& p:points) for (double v:p) if (!std::isfinite(v)) throw std::invalid_argument("Nonfinite material coordinate");
  std::vector<int> parent(points.size()); std::iota(parent.begin(),parent.end(),0);
  std::set<std::array<int,2>> edges;
  for (const auto& t:triangles) {
    for (int v:t) if (v<0 || std::size_t(v)>=points.size()) throw std::out_of_range("Material triangle index outside panel");
    for (int j=0;j<3;++j) { int a=t[j],b=t[(j+1)%3]; if (a>b) std::swap(a,b); edges.insert({a,b}); }
  }
  std::vector<std::pair<double,std::array<int,2>>> candidates;
  for (const auto& e:edges) {
    double distance=std::hypot(points[e[0]][0]-points[e[1]][0],points[e[0]][1]-points[e[1]][1]);
    if (distance<=tolerance) candidates.push_back({distance,e});
  }
  std::sort(candidates.begin(),candidates.end());
  for (const auto& item:candidates) {
    int a=parent[item.second[0]],b=parent[item.second[1]]; if (a==b) continue;
    if (std::hypot(points[a][0]-points[b][0],points[a][1]-points[b][1])>tolerance) continue;
    std::vector<Triangle> current; std::set<int> na,nb,opposite; int shared=0;
    for (const auto& t:triangles) {
      Triangle q{parent[t[0]],parent[t[1]],parent[t[2]]}; if (q[0]==q[1] || q[1]==q[2] || q[2]==q[0]) continue;
      current.push_back(q); bool hasA=std::find(q.begin(),q.end(),a)!=q.end(),hasB=std::find(q.begin(),q.end(),b)!=q.end();
      for (int v:q) if (v!=a && v!=b) { if (hasA) na.insert(v); if (hasB) nb.insert(v); if (hasA && hasB) opposite.insert(v); }
      if (hasA && hasB) ++shared;
    }
    std::set<int> intersection; std::set_intersection(na.begin(),na.end(),nb.begin(),nb.end(),std::inserter(intersection,intersection.begin()));
    if ((shared!=1 && shared!=2) || intersection!=opposite) continue;
    if (shared==2) {
      bool boundaryA=false,boundaryB=false;
      for (int vertex:{a,b}) {
        std::map<int,int> neighbors;
        for (const auto& q:current) if (std::find(q.begin(),q.end(),vertex)!=q.end()) for (int v:q) if (v!=vertex) ++neighbors[v];
        bool boundary=std::any_of(neighbors.begin(),neighbors.end(),[](const auto& n) { return n.second==1; });
        if (vertex==a) boundaryA=boundary; else boundaryB=boundary;
      }
      if (boundaryA && boundaryB) continue;
    }
    int keep=a,drop=b;
    if (std::pair<int,int>{priorities[b],b}<std::pair<int,int>{priorities[a],a}) { keep=b; drop=a; }
    bool valid=true;
    for (std::size_t v=0;v<parent.size();++v) if (parent[v]==drop || parent[v]==keep)
      if (std::hypot(points[v][0]-points[keep][0],points[v][1]-points[keep][1])>tolerance) valid=false;
    for (auto q:current) {
      for (auto& v:q) if (v==drop) v=keep;
      if (q[0]==q[1] || q[1]==q[2] || q[2]==q[0]) continue;
      if (orient(points[q[0]],points[q[1]],points[q[2]])<=0) valid=false;
    }
    if (valid) for (auto& v:parent) if (v==drop) v=keep;
  }
  Prepared out; std::vector<int> compact(points.size(),-1);
  for (std::size_t v=0;v<points.size();++v) if (parent[v]==int(v)) {
    compact[v]=int(out.points.size()); out.representatives.push_back(int(v)); out.points.push_back(points[v]);
  }
  out.mapping.resize(points.size());
  for (std::size_t v=0;v<points.size();++v) {
    out.mapping[v]=compact[parent[v]];
    if (parent[v]!=int(v)) out.aliases.push_back({double(v),double(parent[v]),std::hypot(points[v][0]-points[parent[v]][0],points[v][1]-points[parent[v]][1])});
  }
  std::set<int> used;
  for (const auto& t:triangles) {
    Triangle q{out.mapping[t[0]],out.mapping[t[1]],out.mapping[t[2]]};
    if (q[0]==q[1] || q[1]==q[2] || q[2]==q[0]) continue;
    out.triangles.push_back(q); used.insert(q.begin(),q.end());
  }
  if (used.size()!=out.points.size()) throw std::invalid_argument("panel="+panel+" normalization left an isolated material vertex");
  return out;
}
}
