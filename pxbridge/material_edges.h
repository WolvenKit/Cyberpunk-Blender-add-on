#pragma once
#include "material_domain.h"
#include <pybind11/numpy.h>
#include <pybind11/stl.h>

namespace material {
namespace py = pybind11;
using Coordinates = py::array_t<double, py::array::c_style | py::array::forcecast>;
using Indices = py::array_t<std::int64_t, py::array::c_style | py::array::forcecast>;
using Point = domain::Point;
using Edge = std::array<std::int64_t,2>;

struct Ownership {
  long double squared;
  bool found=false;
  Edge edge{};
  Point point{};
  double factor=0;
  explicit Ownership(double bound):squared(static_cast<long double>(bound)*bound) {}
  void consider(Edge candidate,const Point& a,const Point& b,const Point& query) {
    long double x=static_cast<long double>(b[0])-a[0],y=static_cast<long double>(b[1])-a[1],span=x*x+y*y;
    if (!span) return;
    long double t=((static_cast<long double>(query[0])-a[0])*x+(static_cast<long double>(query[1])-a[1])*y)/span;
    if (!(t>0 && t<1)) return;
    Point q{static_cast<double>(a[0]+t*x),static_cast<double>(a[1]+t*y)};
    long double dx=static_cast<long double>(query[0])-q[0],dy=static_cast<long double>(query[1])-q[1],distance=dx*dx+dy*dy;
    if (distance<squared || (distance==squared && (!found || candidate<edge))) {
      squared=distance;found=true;edge=candidate;point=q;factor=static_cast<double>(t);
    }
  }
  py::dict result(const std::string& panel,std::size_t candidates) const {
    py::dict r;r["source_panel_id"]=panel;r["candidate_count"]=candidates;r["found"]=found;
    if (found) {r["edge"]=edge;r["point"]=point;r["factor"]=factor;r["distance"]=static_cast<double>(std::sqrt(squared));}
    return r;
  }
};

inline py::dict pointOwner(const std::string& panel,const Coordinates& coordinates,const Indices& indices,
                           const Point& query,double bound) {
  if (coordinates.ndim()!=2 || coordinates.shape(1)!=2 || indices.ndim()!=2 ||
      (indices.shape(1)!=2 && indices.shape(1)!=3))
    throw std::invalid_argument("Material edge queries require coordinates (N,2) and edges (M,2) or faces (M,3)");
  if (!std::isfinite(bound) || bound<0) throw std::invalid_argument("Invalid edge ownership bound");
  for (double x:query) if (!std::isfinite(x)) throw std::invalid_argument("Material edge query requires finite coordinates");
  auto p=coordinates.unchecked<2>();auto e=indices.unchecked<2>();Ownership owner(bound);std::size_t candidates=0;
  std::vector<Point> points(p.shape(0));std::vector<std::array<std::int64_t,3>> entries(e.shape(0));
  const int width=static_cast<int>(e.shape(1));
  for (py::ssize_t i=0;i<p.shape(0);++i) points[i]={p(i,0),p(i,1)};
  for (py::ssize_t i=0;i<e.shape(0);++i) for (int j=0;j<width;++j) entries[i][j]=e(i,j);
  Point low{query[0]-bound,query[1]-bound},high{query[0]+bound,query[1]+bound};
  { py::gil_scoped_release release;
    for (const auto& point:points) for (double x:point)
      if (!std::isfinite(x)) throw std::invalid_argument("Material edge query requires finite coordinates");
    for (const auto& entry:entries) {
      for (int j=0;j<width;++j)
        if (entry[j]<0 || std::size_t(entry[j])>=points.size()) throw std::invalid_argument("Material edge index out of range: panel="+panel);
      int count=width==3?3:1;
      for (int j=0;j<count;++j) {
        auto first=entry[j],second=entry[(j+1)%width];if (first==second) continue;
        Edge edge{std::min(first,second),std::max(first,second)};
        const auto &a=points[edge[0]],&b=points[edge[1]];
        if (std::min(a[0],b[0])>high[0] || std::max(a[0],b[0])<low[0] ||
            std::min(a[1],b[1])>high[1] || std::max(a[1],b[1])<low[1]) continue;
        ++candidates;owner.consider(edge,a,b,query);
      }
    }
  }
  return owner.result(panel,candidates);
}

class Edges {
  struct Node { Point low,high; std::size_t begin,end; int left=-1,right=-1; };
  std::string panel_;
  std::vector<Point> points_;
  std::vector<Edge> edges_;
  std::vector<std::size_t> order_;
  std::vector<Node> nodes_;
  int build(std::size_t begin,std::size_t end) {
    Node node{{INFINITY,INFINITY},{-INFINITY,-INFINITY},begin,end};
    for (auto i=begin;i<end;++i) for (auto v:edges_[order_[i]]) for (int axis=0;axis<2;++axis) {
      node.low[axis]=std::min(node.low[axis],points_[v][axis]);
      node.high[axis]=std::max(node.high[axis],points_[v][axis]);
    }
    int index=static_cast<int>(nodes_.size()); nodes_.push_back(node);
    if (end-begin>8) {
      int axis=node.high[0]-node.low[0]>=node.high[1]-node.low[1]?0:1;
      auto middle=begin+(end-begin)/2;
      std::nth_element(order_.begin()+begin,order_.begin()+middle,order_.begin()+end,[&](auto a,auto b) {
        const auto &x=edges_[a],&y=edges_[b];
        long double cx=static_cast<long double>(points_[x[0]][axis])+points_[x[1]][axis];
        long double cy=static_cast<long double>(points_[y[0]][axis])+points_[y[1]][axis];
        return cx!=cy?cx<cy:a<b;
      });
      nodes_[index].left=build(begin,middle); nodes_[index].right=build(middle,end);
    }
    return index;
  }
  std::vector<std::size_t> candidates(const Point& low,const Point& high) const {
    std::vector<std::size_t> result; std::vector<int> work;
    if (!nodes_.empty()) work.push_back(0);
    while (!work.empty()) {
      int index=work.back();work.pop_back(); const auto& n=nodes_[index];
      if (n.low[0]>high[0] || n.low[1]>high[1] || n.high[0]<low[0] || n.high[1]<low[1]) continue;
      if (n.left<0) for (auto i=n.begin;i<n.end;++i) result.push_back(order_[i]);
      else { work.push_back(n.right);work.push_back(n.left); }
    }
    return result;
  }
  static long double cross(long double x,long double y,long double u,long double v) { return x*v-y*u; }
  static void finite(const Point& p) {
    for (double x:p) if (!std::isfinite(x)) throw std::invalid_argument("Material edge query requires finite coordinates");
  }
public:
  Edges(std::string panel,const Coordinates& coordinates,const Indices& indices):panel_(std::move(panel)) {
    if (coordinates.ndim()!=2 || coordinates.shape(1)!=2 || indices.ndim()!=2 ||
        (indices.shape(1)!=2 && indices.shape(1)!=3))
      throw std::invalid_argument("Material edge queries require coordinates (N,2) and edges (M,2) or faces (M,3)");
    auto p=coordinates.unchecked<2>(); auto e=indices.unchecked<2>();
    for (py::ssize_t i=0;i<coordinates.shape(0);++i) { Point v{p(i,0),p(i,1)};finite(v);points_.push_back(v); }
    std::set<Edge> unique;
    for (py::ssize_t i=0;i<indices.shape(0);++i) {
      for (py::ssize_t j=0;j<indices.shape(1);++j)
        if (e(i,j)<0 || std::size_t(e(i,j))>=points_.size()) throw std::invalid_argument("Material edge index out of range: panel="+panel_);
      int count=indices.shape(1)==3?3:1;
      for (int j=0;j<count;++j) {
        auto a=e(i,j),b=e(i,(j+1)%indices.shape(1)); if (a==b) continue;
        unique.insert({std::min(a,b),std::max(a,b)});
      }
    }
    edges_.assign(unique.begin(),unique.end());order_.resize(edges_.size());std::iota(order_.begin(),order_.end(),0);
    if (!edges_.empty()) build(0,edges_.size());
  }
  py::dict owner(const Point& point,double bound) const {
    finite(point); if (!std::isfinite(bound) || bound<0) throw std::invalid_argument("Invalid edge ownership bound");
    auto ids=candidates({point[0]-bound,point[1]-bound},{point[0]+bound,point[1]+bound});
    Ownership owner(bound);
    { py::gil_scoped_release release;
      for (auto index:ids) {
        auto edge=edges_[index]; const auto &a=points_[edge[0]],&b=points_[edge[1]];
        owner.consider(edge,a,b,point);
      }
    }
    return owner.result(panel_,ids.size());
  }
  py::list events(std::int64_t start,std::int64_t end) const {
    if (start<0 || end<0 || std::size_t(start)>=points_.size() || std::size_t(end)>=points_.size() || start==end)
      throw std::invalid_argument("Invalid material interval endpoints: panel="+panel_);
    const auto &a=points_[start],&b=points_[end];
    long double x=static_cast<long double>(b[0])-a[0],y=static_cast<long double>(b[1])-a[1],squared=x*x+y*y;
    if (!squared) throw std::invalid_argument("Collapsed material interval: panel="+panel_);
    struct Event { double factor;std::int64_t vertex; Edge edge;Point point;double edgeFactor; };
    std::vector<Event> events;
    auto ids=candidates({std::min(a[0],b[0]),std::min(a[1],b[1])},{std::max(a[0],b[0]),std::max(a[1],b[1])});
    { py::gil_scoped_release release;
      for (std::size_t i=0;i<points_.size();++i) if (i!=std::size_t(start) && i!=std::size_t(end) && domain::on(a,b,points_[i])) {
        const auto& p=points_[i];double t=static_cast<double>(((static_cast<long double>(p[0])-a[0])*x+(static_cast<long double>(p[1])-a[1])*y)/squared);
        if (t>0 && t<1) events.push_back({t,static_cast<std::int64_t>(i),{-1,-1},p,0});
      }
      for (auto index:ids) {
        auto edge=edges_[index];const auto &c=points_[edge[0]],&d=points_[edge[1]];
        if (domain::orient(a,b,c)*domain::orient(a,b,d)>=0 || domain::orient(c,d,a)*domain::orient(c,d,b)>=0) continue;
        long double u=static_cast<long double>(d[0])-c[0],v=static_cast<long double>(d[1])-c[1];
        long double cx=static_cast<long double>(c[0])-a[0],cy=static_cast<long double>(c[1])-a[1],denominator=cross(x,y,u,v);
        long double t=cross(cx,cy,u,v)/denominator,s=cross(cx,cy,x,y)/denominator;
        if (!(t>0 && t<1 && s>0 && s<1)) throw std::invalid_argument("Intersection construction exhausted: panel="+panel_);
        Point p{static_cast<double>(c[0]+s*u),static_cast<double>(c[1]+s*v)};finite(p);
        events.push_back({static_cast<double>(t),-1,edge,p,static_cast<double>(s)});
      }
    }
    std::sort(events.begin(),events.end(),[](const auto& a,const auto& b){return a.factor!=b.factor?a.factor<b.factor:a.vertex!=b.vertex?a.vertex>b.vertex:a.edge<b.edge;});
    py::list result;
    for (const auto& e:events) {py::dict r;r["factor"]=e.factor;r["vertex"]=e.vertex;r["edge"]=e.edge;r["point"]=e.point;r["edge_factor"]=e.edgeFactor;result.append(r);}
    return result;
  }
};
}
