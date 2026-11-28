#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace curve {
using Point = std::array<double, 2>;
using Range = std::array<double, 2>;

class Curve2D {
  std::string panel_, feature_, kind_;
  std::array<Point, 4> points_;
  double bulge_;

  [[noreturn]] void fail(const std::string& reason, double first, double last) const {
    std::ostringstream out;
    out << std::setprecision(17) << "Curve refinement rejected: panel=" << panel_
        << " feature=" << feature_ << " t_start=" << first << " t_end=" << last << " " << reason;
    throw std::invalid_argument(out.str());
  }
  void validateRange(double first, double last) const {
    if (!std::isfinite(first) || !std::isfinite(last) || first < 0 || first > 1 || last < 0 || last > 1)
      fail("parameters must be finite within 0..1", first, last);
  }
  double outward(long double value) const {
    if (value == 0) return 0;
    const double result = std::nextafter(static_cast<double>(value), std::numeric_limits<double>::infinity());
    if (!std::isfinite(result)) fail("arithmetic range exhausted",0,1);
    return result;
  }
  Range bound(double first, double last) const {
    validateRange(first, last);
    const long double low = std::min(first, last), high = std::max(first, last), width = high-low;
    auto length = [](const auto& p) { return std::hypot(p[0], p[1]); };
    std::array<long double, 2> chord{};
    for (int axis=0; axis<2; ++axis)
      chord[axis] = static_cast<long double>(points_[3][axis])-points_[0][axis];
    if (kind_ == "LINE" || (kind_ == "ARC" && std::abs(bulge_) <= 1e-9))
      return {0, outward(width*length(chord))};
    if (kind_ == "ARC") {
      const long double bulge = bulge_, angle = 4*std::atan(bulge);
      const long double radius = length(chord)*(1+bulge*bulge)/(4*std::abs(bulge));
      return {outward(width*width*radius*angle*angle/8), outward(width*radius*std::abs(angle))};
    }
    std::array<std::array<long double, 2>, 3> velocity{};
    std::array<std::array<long double, 2>, 2> acceleration{};
    for (int axis=0; axis<2; ++axis) {
      const long double a=points_[0][axis], b=points_[1][axis], c=points_[2][axis], d=points_[3][axis];
      auto derivative = [&](long double t) {
        return 3*((1-t)*(1-t)*(b-a)+2*(1-t)*t*(c-b)+t*t*(d-c));
      };
      auto second = [&](long double t) { return 6*((1-t)*(c-2*b+a)+t*(d-2*c+b)); };
      velocity[0][axis]=derivative(low); velocity[2][axis]=derivative(high);
      velocity[1][axis]=velocity[0][axis]+width*second(low)/2;
      acceleration[0][axis]=second(low); acceleration[1][axis]=second(high);
    }
    // Linear interpolation remainder: ||r-chord|| <= h^2 sup||r''||/8.
    const auto speed = std::max({length(velocity[0]),length(velocity[1]),length(velocity[2])});
    const auto curvature = std::max(length(acceleration[0]),length(acceleration[1]));
    return {outward(width*width*curvature/8), outward(width*speed)};
  }

public:
  Point evaluate(double t) const {
    validateRange(t,t);Point value{};
    double dx=points_[3][0]-points_[0][0],dy=points_[3][1]-points_[0][1];
    if (kind_=="LINE" || (kind_=="ARC" && (std::sqrt(dx*dx+dy*dy)<=1e-9 || std::abs(bulge_)<=1e-9))) {
      return {points_[0][0]+dx*t,points_[0][1]+dy*t};
    }
    if (kind_=="BEZIER") {
      double mt=1-t;
      for (int axis=0;axis<2;++axis)
        value[axis]=std::pow(mt,3.)*points_[0][axis]+3*std::pow(mt,2.)*t*points_[1][axis]+
                    3*mt*std::pow(t,2.)*points_[2][axis]+std::pow(t,3.)*points_[3][axis];
      return value;
    }
    double length=std::sqrt(dx*dx+dy*dy),theta=4*std::atan(bulge_);
    double radius=length*(1+bulge_*bulge_)/(4*std::abs(bulge_));
    double offset=length*(1-bulge_*bulge_)/(4*bulge_);
    Point center{(points_[0][0]+points_[3][0])*.5-dy/length*offset,
                 (points_[0][1]+points_[3][1])*.5+dx/length*offset};
    double angle=std::atan2(points_[0][1]-center[1],points_[0][0]-center[0])+theta*t;
    return {center[0]+radius*std::cos(angle),center[1]+radius*std::sin(angle)};
  }
  std::vector<Range> nearestParameters(const std::vector<Point>& queries) const {
    // Each query refines its nearest of 129 samples by a fixed golden-section search between its neighbours.
    if (queries.size()>65536) fail("nearest-query budget exhausted",0,1);
    std::array<Point,129> samples;
    for (int i=0;i<=128;++i) samples[i]=evaluate(double(i)/128);
    auto distance=[](const Point& a,const Point& b) {double x=a[0]-b[0],y=a[1]-b[1];return std::sqrt(x*x+y*y);};
    std::vector<Range> result;result.reserve(queries.size());double ratio=(std::sqrt(5.)-1)/2;
    for (const auto& q:queries) {
      for (double v:q) if (!std::isfinite(v)) fail("nearest query must be finite",0,1);
      int nearest=0;double best=distance(samples[0],q);
      for (int i=1;i<=128;++i) {double d=distance(samples[i],q);if(d<best){best=d;nearest=i;}}
      double low=double(std::max(nearest-1,0))/128,high=double(std::min(nearest+1,128))/128;
      for (int i=0;i<40;++i) {
        double a=high-ratio*(high-low),b=low+ratio*(high-low);
        if (distance(evaluate(a),q)<distance(evaluate(b),q)) high=b; else low=a;
      }
      double t=.5*(low+high);double d=distance(evaluate(t),q);
      if (!std::isfinite(d)) fail("nearest-query arithmetic exhausted",0,1);
      result.push_back({t,d});
    }
    return result;
  }
  Curve2D(std::string panel, std::string feature, std::string kind, std::array<Point,4> points, double bulge)
      : panel_(std::move(panel)), feature_(std::move(feature)), kind_(std::move(kind)), points_(points), bulge_(bulge) {
    if (kind_ != "LINE" && kind_ != "BEZIER" && kind_ != "ARC") fail("unsupported curve type",0,1);
    for (const auto& point : points_) for (double value : point)
      if (!std::isfinite(value)) fail("coordinates must be finite",0,1);
    if (!std::isfinite(bulge_)) fail("arc bulge must be finite",0,1);
  }
  std::vector<Range> bounds(const std::vector<Range>& intervals) const {
    std::vector<Range> result; result.reserve(intervals.size());
    for (const auto& interval : intervals) result.push_back(bound(interval[0],interval[1]));
    return result;
  }
  std::vector<double> refine(const std::vector<double>& anchors, double tolerance, double lengthLimit,
                             int maxDepth, std::size_t maxSamples) const {
    if (!std::isfinite(tolerance) || tolerance<=0 || !std::isfinite(lengthLimit) || lengthLimit<=0 ||
        maxDepth<0 || maxDepth>24 || maxSamples<2 || maxSamples>1048576)
      fail("invalid refinement limits",0,1);
    if (anchors.size()<2 || anchors.size()>maxSamples) fail("invalid anchor count",0,1);
    for (std::size_t i=0;i<anchors.size();++i) {
      validateRange(anchors[i],anchors[i]);
      if (i && anchors[i]<=anchors[i-1]) fail("anchors must be strictly increasing",anchors[i-1],anchors[i]);
    }
    struct Work { double first,last; int depth; };
    std::vector<double> output{anchors[0]};
    std::vector<Work> work;
    std::size_t tests=0;
    for (std::size_t i=1;i<anchors.size();++i) {
      work.push_back({anchors[i-1],anchors[i],0});
      while (!work.empty()) {
        const auto next=work.back(); work.pop_back();
        const auto limits=bound(next.first,next.last);
        if (++tests>2*maxSamples) fail("interval work budget exhausted",next.first,next.last);
        if (limits[0]<=tolerance && limits[1]<=lengthLimit) {
          if (output.size()>=maxSamples) fail("sample budget exhausted",next.first,next.last);
          output.push_back(next.last); continue;
        }
        const double middle=next.first+(next.last-next.first)/2;
        if (next.depth>=maxDepth || middle==next.first || middle==next.last)
          fail("refinement depth exhausted",next.first,next.last);
        work.push_back({middle,next.last,next.depth+1}); work.push_back({next.first,middle,next.depth+1});
      }
    }
    return output;
  }
};
}
